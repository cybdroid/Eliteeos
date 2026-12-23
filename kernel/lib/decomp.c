/*
 * Streaming decompressors: gzip (RFC 1952/1951), xz with LZMA2 (the .xz container), and Zstandard (RFC 8878).
 * Everything is written from the format descriptions. A decoder keeps a ring of recent output (the "window"):
 * it decodes one piece at a time into the ring, hands it out, and only then decodes the next piece.
 */
#include <kernel.h>
#include <mm.h>
#include <decomp.h>

#define INBUF 32768
#define MAX_WINDOW (512u << 20)          /* large programs are packed with 256 MiB dictionaries */
#define MIN_WINDOW (4u << 20)

struct inbuf {
    struct dsrc *src;
    uint8_t buf[INBUF];
    size_t pos, len;
    bool eof, err;
};

struct gz;
struct xz;
struct zs;

struct decoder {
    int kind;
    struct inbuf in;
    char error[96];
    bool failed, done;
    uint8_t *win;
    size_t wsize, wpos;
    size_t avail;                   /* produced, not yet handed out */
    uint64_t total;
    size_t hist;                    /* bytes of history that may be referenced (capped at wsize) */
    struct gz *gz;
    struct xz *xz;
    struct zs *zs;
};

static bool fail(struct decoder *d, const char *msg)
{
    if (!d->failed) {
        d->failed = true;
        strlcpy(d->error, msg, sizeof(d->error));
    }
    return false;
}

/* ------------------------------------------------------------------------
 * input
 * ---------------------------------------------------------------------- */

static bool in_fill(struct inbuf *b)
{
    if (b->eof || b->err) return false;
    long n = b->src->read(b->src->ctx, b->buf, sizeof(b->buf));
    if (n < 0) { b->err = true; return false; }
    if (n == 0) { b->eof = true; return false; }
    b->pos = 0;
    b->len = (size_t)n;
    return true;
}

static int in_get(struct inbuf *b)
{
    if (b->pos >= b->len && !in_fill(b)) return -1;
    return b->buf[b->pos++];
}

/* exactly n bytes, or fewer at the end of the input */
static size_t in_read(struct inbuf *b, void *dst, size_t n)
{
    uint8_t *o = dst;
    size_t done = 0;
    while (done < n) {
        if (b->pos >= b->len && !in_fill(b)) break;
        size_t c = MIN(n - done, b->len - b->pos);
        memcpy(o + done, b->buf + b->pos, c);
        b->pos += c;
        done += c;
    }
    return done;
}

static bool in_at_end(struct inbuf *b)
{
    if (b->pos < b->len) return false;
    return !in_fill(b);
}

/* ------------------------------------------------------------------------
 * output ring
 * ---------------------------------------------------------------------- */

static inline void wput(struct decoder *d, uint8_t b)
{
    d->win[d->wpos] = b;
    if (++d->wpos == d->wsize) d->wpos = 0;
    d->avail++;
    d->total++;
    if (d->hist < d->wsize) d->hist++;
}

static inline uint8_t wback(const struct decoder *d, size_t dist)           /* dist >= 1 */
{
    size_t i = d->wpos >= dist ? d->wpos - dist : d->wpos + d->wsize - dist;
    return d->win[i];
}

/* the bytes dist back, len of them (the source may overlap what is being written) */
static void wcopy_counted(struct decoder *d, size_t dist, size_t len)
{
    size_t src = d->wpos >= dist ? d->wpos - dist : d->wpos + d->wsize - dist;
    if (dist >= len && src + len <= d->wsize && d->wpos + len <= d->wsize) {
        memcpy(d->win + d->wpos, d->win + src, len);
        d->wpos += len;
        if (d->wpos == d->wsize) d->wpos = 0;
    } else {
        for (size_t i = 0; i < len; i++) {
            d->win[d->wpos] = d->win[src];
            if (++src == d->wsize) src = 0;
            if (++d->wpos == d->wsize) d->wpos = 0;
        }
    }
    d->avail += len;
    d->total += len;
    d->hist = MIN(d->hist + len, d->wsize);
}

/* ------------------------------------------------------------------------
 * CRC-32 (for the headers of xz; the data checks are left to the callers' own hashes)
 * ---------------------------------------------------------------------- */

static uint32_t crc32_bytes(const uint8_t *p, size_t n)
{
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(c & 1));
    }
    return ~c;
}

/* ========================================================================
 * gzip
 * ====================================================================== */

#define GZ_FAST 10

struct gz_huff {
    uint16_t fast[1 << GZ_FAST];        /* (symbol << 4) | length for codes up to GZ_FAST bits, 0 if longer */
    uint16_t count[16];
    uint16_t symbol[320];
};

struct gz {
    int state;                          /* 0 member header, 1 block header, 2 stored, 3 huffman, 4 trailer */
    uint32_t bitbuf;
    int bitcnt;
    bool last;
    size_t stored_left;
    struct gz_huff lit, dist;
    int members;
};

static const uint16_t gz_len_base[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258 };
static const uint8_t gz_len_extra[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
static const uint16_t gz_dist_base[30] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577 };
static const uint8_t gz_dist_extra[30] = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };

static bool gz_need(struct decoder *d, int n)
{
    struct gz *g = d->gz;
    while (g->bitcnt < n) {
        int b = in_get(&d->in);
        if (b < 0) return false;
        g->bitbuf |= (uint32_t)b << g->bitcnt;
        g->bitcnt += 8;
    }
    return true;
}

static bool gz_bits(struct decoder *d, int n, uint32_t *v)
{
    struct gz *g = d->gz;
    if (n == 0) { *v = 0; return true; }
    if (!gz_need(d, n)) return false;
    *v = g->bitbuf & ((1u << n) - 1);
    g->bitbuf >>= n;
    g->bitcnt -= n;
    return true;
}

static void gz_build(struct gz_huff *h, const uint8_t *lens, int n)
{
    uint16_t offs[16];
    memset(h->count, 0, sizeof(h->count));
    memset(h->fast, 0, sizeof(h->fast));
    for (int i = 0; i < n; i++) h->count[lens[i]]++;
    h->count[0] = 0;
    offs[1] = 0;
    for (int i = 1; i < 15; i++) offs[i + 1] = (uint16_t)(offs[i] + h->count[i]);
    for (int i = 0; i < n; i++)
        if (lens[i]) h->symbol[offs[lens[i]]++] = (uint16_t)i;
    /* the fast table: every code of up to GZ_FAST bits, replicated over the bits that follow it */
    int code = 0, idx = 0;
    for (int len = 1; len <= GZ_FAST; len++) {
        for (int k = 0; k < h->count[len]; k++, idx++, code++) {
            uint16_t sym = h->symbol[idx];
            int rev = 0;
            for (int b = 0; b < len; b++) if (code & (1 << b)) rev |= 1 << (len - 1 - b);   /* deflate packs codes MSB first */
            for (int fill = rev; fill < (1 << GZ_FAST); fill += 1 << len) h->fast[fill] = (uint16_t)((sym << 4) | len);
        }
        code <<= 1;
    }
}

/* the next symbol, -1 on a damaged code, -2 when the input ran out */
static int gz_decode(struct decoder *d, const struct gz_huff *h)
{
    struct gz *g = d->gz;
    /* try to hold enough bits for the fast path, but at the end of the input take what is there */
    while (g->bitcnt < 15) {
        int b = in_get(&d->in);
        if (b < 0) break;
        g->bitbuf |= (uint32_t)b << g->bitcnt;
        g->bitcnt += 8;
    }
    if (g->bitcnt == 0) return -2;
    uint16_t e = h->fast[g->bitbuf & ((1 << GZ_FAST) - 1)];
    if (e && (e & 15) <= g->bitcnt) {
        g->bitbuf >>= e & 15;
        g->bitcnt -= e & 15;
        return e >> 4;
    }
    int code = 0, first = 0, index = 0;
    for (int len = 1; len < 16; len++) {
        if (len > g->bitcnt) return -2;
        code |= (int)((g->bitbuf >> (len - 1)) & 1);
        int count = h->count[len];
        if (code - count < first) {
            g->bitbuf >>= len;
            g->bitcnt -= len;
            return h->symbol[index + (code - first)];
        }
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    return -1;
}

static bool gz_header(struct decoder *d)
{
    uint8_t h[10];
    size_t n = in_read(&d->in, h, 10);
    if (n == 0 && d->gz->members > 0) { d->done = true; return true; }
    if (n < 10 || h[0] != 0x1F || h[1] != 0x8B) {
        if (d->gz->members > 0) { d->done = true; return true; }       /* padding after the last member */
        return fail(d, "not a gzip stream");
    }
    if (h[2] != 8) return fail(d, "gzip: unknown compression method");
    uint8_t flags = h[3];
    if (flags & 4) {
        int a = in_get(&d->in), b = in_get(&d->in);
        if (a < 0 || b < 0) return fail(d, "gzip: damaged header");
        size_t len = (size_t)a | ((size_t)b << 8);
        for (size_t i = 0; i < len; i++) if (in_get(&d->in) < 0) return fail(d, "gzip: damaged header");
    }
    for (int bit = 8; bit <= 16; bit <<= 1) {                           /* name, comment */
        if (!(flags & bit)) continue;
        int c;
        while ((c = in_get(&d->in)) > 0) { }
        if (c < 0) return fail(d, "gzip: damaged header");
    }
    if (flags & 2) { in_get(&d->in); in_get(&d->in); }
    d->gz->state = 1;
    d->gz->bitbuf = 0;
    d->gz->bitcnt = 0;
    d->hist = 0;
    return true;
}

static bool gz_block_header(struct decoder *d)
{
    struct gz *g = d->gz;
    uint32_t v;
    if (!gz_bits(d, 3, &v)) return fail(d, "gzip: unexpected end of data");
    g->last = v & 1;
    int type = (int)(v >> 1);
    if (type == 0) {
        g->bitbuf >>= g->bitcnt & 7;                                    /* to a byte boundary */
        g->bitcnt -= g->bitcnt & 7;
        uint32_t len, nlen;
        if (!gz_bits(d, 16, &len) || !gz_bits(d, 16, &nlen)) return fail(d, "gzip: unexpected end of data");
        if ((len ^ 0xFFFF) != nlen) return fail(d, "gzip: damaged stored block");
        g->stored_left = len;
        g->state = 2;
        return true;
    }
    if (type == 3) return fail(d, "gzip: damaged block");
    uint8_t lens[320];
    if (type == 1) {
        int i = 0;
        for (; i < 144; i++) lens[i] = 8;
        for (; i < 256; i++) lens[i] = 9;
        for (; i < 280; i++) lens[i] = 7;
        for (; i < 288; i++) lens[i] = 8;
        gz_build(&g->lit, lens, 288);
        for (i = 0; i < 30; i++) lens[i] = 5;
        gz_build(&g->dist, lens, 30);
    } else {
        uint32_t nlen, ndist, ncode;
        if (!gz_bits(d, 5, &nlen) || !gz_bits(d, 5, &ndist) || !gz_bits(d, 4, &ncode)) return fail(d, "gzip: unexpected end of data");
        nlen += 257; ndist += 1; ncode += 4;
        if (nlen > 286 || ndist > 30) return fail(d, "gzip: damaged block");
        static const uint8_t order[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
        uint8_t cl[19];
        memset(cl, 0, sizeof(cl));
        for (uint32_t i = 0; i < ncode; i++) {
            uint32_t b;
            if (!gz_bits(d, 3, &b)) return fail(d, "gzip: unexpected end of data");
            cl[order[i]] = (uint8_t)b;
        }
        struct gz_huff lc;
        gz_build(&lc, cl, 19);
        uint32_t idx = 0;
        while (idx < nlen + ndist) {
            int sym = gz_decode(d, &lc);
            if (sym < 0) return fail(d, "gzip: damaged block");
            if (sym < 16) { lens[idx++] = (uint8_t)sym; continue; }
            uint32_t rep, extra;
            uint8_t val = 0;
            if (sym == 16) {
                if (!idx) return fail(d, "gzip: damaged block");
                val = lens[idx - 1];
                if (!gz_bits(d, 2, &extra)) return fail(d, "gzip: unexpected end of data");
                rep = 3 + extra;
            } else if (sym == 17) {
                if (!gz_bits(d, 3, &extra)) return fail(d, "gzip: unexpected end of data");
                rep = 3 + extra;
            } else {
                if (!gz_bits(d, 7, &extra)) return fail(d, "gzip: unexpected end of data");
                rep = 11 + extra;
            }
            if (idx + rep > nlen + ndist) return fail(d, "gzip: damaged block");
            while (rep--) lens[idx++] = val;
        }
        gz_build(&g->lit, lens, (int)nlen);
        gz_build(&g->dist, lens + nlen, (int)ndist);
    }
    g->state = 3;
    return true;
}

/* decode up to about 64 KiB of output */
static bool gz_refill(struct decoder *d)
{
    struct gz *g = d->gz;
    size_t limit = 65536;
    for (;;) {
        if (d->avail >= limit) return true;
        switch (g->state) {
        case 0:
            if (!gz_header(d)) return false;
            if (d->done) return true;
            break;
        case 1:
            if (!gz_block_header(d)) return false;
            break;
        case 2:
            if (!g->stored_left) { g->state = g->last ? 4 : 1; break; }
            while (g->stored_left && d->avail < limit) {
                uint32_t b;
                if (!gz_bits(d, 8, &b)) return fail(d, "gzip: unexpected end of data");
                wput(d, (uint8_t)b);
                g->stored_left--;
            }
            break;
        case 3: {
            while (d->avail < limit) {
                int sym = gz_decode(d, &g->lit);
                if (sym < 0) return fail(d, sym == -2 ? "gzip: unexpected end of data" : "gzip: damaged data");
                if (sym < 256) { wput(d, (uint8_t)sym); continue; }
                if (sym == 256) { g->state = g->last ? 4 : 1; break; }
                sym -= 257;
                if (sym >= 29) return fail(d, "gzip: damaged data");
                uint32_t extra, len, dsym, dist;
                if (!gz_bits(d, gz_len_extra[sym], &extra)) return fail(d, "gzip: unexpected end of data");
                len = gz_len_base[sym] + extra;
                int ds = gz_decode(d, &g->dist);
                if (ds < 0 || ds >= 30) return fail(d, "gzip: damaged data");
                dsym = (uint32_t)ds;
                if (!gz_bits(d, gz_dist_extra[dsym], &extra)) return fail(d, "gzip: unexpected end of data");
                dist = gz_dist_base[dsym] + extra;
                if (dist > d->hist) return fail(d, "gzip: damaged data");
                wcopy_counted(d, dist, len);
            }
            break;
        }
        case 4: {
            g->bitbuf >>= g->bitcnt & 7;                                /* the trailer starts on a byte boundary */
            g->bitcnt -= g->bitcnt & 7;
            uint32_t skip;
            for (int i = 0; i < 8; i++) {
                if (g->bitcnt >= 8) { g->bitbuf >>= 8; g->bitcnt -= 8; continue; }
                if (!gz_bits(d, 8, &skip)) return fail(d, "gzip: unexpected end of data");
            }
            g->members++;
            g->state = 0;
            if (in_at_end(&d->in) && g->bitcnt == 0) { d->done = true; return true; }
            break;
        }
        }
        if (d->failed) return false;
    }
}

/* ========================================================================
 * LZMA2 inside xz
 * ====================================================================== */

#define LZMA_PROB_BITS 11
#define LZMA_PROB_INIT (1u << (LZMA_PROB_BITS - 1))
#define LZMA_MOVE 5
#define LZMA_LEN_LOW_SYMS 8
#define LZMA_LEN_MID_SYMS 8
#define LZMA_LEN_HIGH_SYMS 256
#define LZMA_STATES 12
#define LZMA_POS_STATES 16

struct lzma_len {
    uint16_t choice, choice2;
    uint16_t low[LZMA_POS_STATES][LZMA_LEN_LOW_SYMS];
    uint16_t mid[LZMA_POS_STATES][LZMA_LEN_MID_SYMS];
    uint16_t high[LZMA_LEN_HIGH_SYMS];
};

struct lzma {
    uint32_t range, code;
    const uint8_t *p, *end;
    bool overrun;
    int lc, lp, pb;
    int state;
    uint32_t rep0, rep1, rep2, rep3;
    uint16_t is_match[LZMA_STATES][LZMA_POS_STATES];
    uint16_t is_rep[LZMA_STATES], is_rep0[LZMA_STATES], is_rep1[LZMA_STATES], is_rep2[LZMA_STATES];
    uint16_t is_rep0_long[LZMA_STATES][LZMA_POS_STATES];
    uint16_t pos_slot[4][64];
    uint16_t pos_special[115];
    uint16_t align[16];
    struct lzma_len match_len, rep_len;
    uint16_t *literal;                  /* 0x300 << (lc + lp) */
    size_t literal_cap;
};

struct xz {
    int stage;                          /* 0 stream header, 1 block header or index, 2 in a block, 3 stream footer */
    int check_size;
    uint32_t dict_size;
    struct lzma lz;
    uint8_t *chunk;                     /* one compressed chunk */
    bool need_dict_reset, need_props;
    uint64_t blk_data;                  /* compressed bytes of the block so far (for its padding) */
    uint64_t pos;                       /* uncompressed bytes since the last dictionary reset */
    int streams;
};

static inline uint32_t rc_byte(struct lzma *l)
{
    if (l->p >= l->end) { l->overrun = true; return 0; }
    return *l->p++;
}

static inline void rc_norm(struct lzma *l)
{
    if (l->range < (1u << 24)) {
        l->range <<= 8;
        l->code = (l->code << 8) | rc_byte(l);
    }
}

static inline int rc_bit(struct lzma *l, uint16_t *prob)
{
    rc_norm(l);
    uint32_t bound = (l->range >> LZMA_PROB_BITS) * *prob;
    if (l->code < bound) {
        l->range = bound;
        *prob += (uint16_t)((2048 - *prob) >> LZMA_MOVE);
        return 0;
    }
    l->range -= bound;
    l->code -= bound;
    *prob -= (uint16_t)(*prob >> LZMA_MOVE);
    return 1;
}

static inline uint32_t rc_direct(struct lzma *l, int nbits)
{
    uint32_t r = 0;
    while (nbits--) {
        rc_norm(l);
        l->range >>= 1;
        l->code -= l->range;
        uint32_t t = 0 - (l->code >> 31);
        l->code += l->range & t;
        r = (r << 1) + (t + 1);
    }
    return r;
}

static inline uint32_t rc_tree(struct lzma *l, uint16_t *probs, int nbits)
{
    uint32_t m = 1;
    for (int i = 0; i < nbits; i++) m = (m << 1) + (uint32_t)rc_bit(l, &probs[m]);
    return m - (1u << nbits);
}

static inline uint32_t rc_tree_rev(struct lzma *l, uint16_t *probs, int nbits)
{
    uint32_t m = 1, r = 0;
    for (int i = 0; i < nbits; i++) {
        uint32_t b = (uint32_t)rc_bit(l, &probs[m]);
        m = (m << 1) + b;
        r |= b << i;
    }
    return r;
}

static void lzma_len_init(struct lzma_len *x)
{
    x->choice = x->choice2 = LZMA_PROB_INIT;
    for (int i = 0; i < LZMA_POS_STATES; i++)
        for (int k = 0; k < LZMA_LEN_LOW_SYMS; k++) x->low[i][k] = x->mid[i][k] = LZMA_PROB_INIT;
    for (int i = 0; i < LZMA_LEN_HIGH_SYMS; i++) x->high[i] = LZMA_PROB_INIT;
}

static void lzma_reset_state(struct lzma *l)
{
    l->state = 0;
    l->rep0 = l->rep1 = l->rep2 = l->rep3 = 0;
    for (int i = 0; i < LZMA_STATES; i++) {
        for (int k = 0; k < LZMA_POS_STATES; k++) l->is_match[i][k] = l->is_rep0_long[i][k] = LZMA_PROB_INIT;
        l->is_rep[i] = l->is_rep0[i] = l->is_rep1[i] = l->is_rep2[i] = LZMA_PROB_INIT;
    }
    for (int i = 0; i < 4; i++)
        for (int k = 0; k < 64; k++) l->pos_slot[i][k] = LZMA_PROB_INIT;
    for (int i = 0; i < 115; i++) l->pos_special[i] = LZMA_PROB_INIT;
    for (int i = 0; i < 16; i++) l->align[i] = LZMA_PROB_INIT;
    lzma_len_init(&l->match_len);
    lzma_len_init(&l->rep_len);
    size_t n = (size_t)0x300 << (l->lc + l->lp);
    for (size_t i = 0; i < n; i++) l->literal[i] = LZMA_PROB_INIT;
}

static uint32_t lzma_len_decode(struct lzma *l, struct lzma_len *x, uint32_t pos_state)
{
    if (!rc_bit(l, &x->choice)) return rc_tree(l, x->low[pos_state], 3);
    if (!rc_bit(l, &x->choice2)) return LZMA_LEN_LOW_SYMS + rc_tree(l, x->mid[pos_state], 3);
    return LZMA_LEN_LOW_SYMS + LZMA_LEN_MID_SYMS + rc_tree(l, x->high, 8);
}

/* decode one LZMA2 chunk: `usize` bytes of output from the range-coded data already in l->p..l->end */
static bool lzma_decode_chunk(struct decoder *d, size_t usize)
{
    struct lzma *l = &d->xz->lz;
    uint32_t pos_mask = (1u << l->pb) - 1, lit_pos_mask = (1u << l->lp) - 1;
    size_t produced = 0;
    uint64_t pos = d->xz->pos;                                          /* position for the context bits */
    while (produced < usize) {
        if (l->overrun) return fail(d, "xz: damaged data (chunk too short)");
        uint32_t pos_state = (uint32_t)pos & pos_mask;
        if (!rc_bit(l, &l->is_match[l->state][pos_state])) {
            uint32_t prev = d->hist ? wback(d, 1) : 0;
            uint16_t *probs = l->literal + 0x300 * (((uint32_t)pos & lit_pos_mask) << l->lc) + 0x300 * (prev >> (8 - l->lc));
            uint32_t sym = 1;
            if (l->state >= 7) {
                if (d->hist <= l->rep0) return fail(d, "xz: damaged data");
                uint32_t match_byte = wback(d, l->rep0 + 1), offset = 0x100;
                do {
                    match_byte <<= 1;
                    uint32_t match_bit = match_byte & offset;
                    uint32_t bit = (uint32_t)rc_bit(l, &probs[offset + match_bit + sym]);
                    sym = (sym << 1) | bit;
                    offset &= bit ? match_bit : ~match_bit;
                } while (sym < 0x100);
            } else {
                do sym = (sym << 1) | (uint32_t)rc_bit(l, &probs[sym]); while (sym < 0x100);
            }
            wput(d, (uint8_t)sym);
            produced++;
            pos++;
            l->state = l->state < 4 ? 0 : l->state < 10 ? l->state - 3 : l->state - 6;
            continue;
        }
        uint32_t len;
        if (!rc_bit(l, &l->is_rep[l->state])) {
            l->rep3 = l->rep2;
            l->rep2 = l->rep1;
            l->rep1 = l->rep0;
            len = lzma_len_decode(l, &l->match_len, pos_state);
            l->state = l->state < 7 ? 7 : 10;
            uint32_t slot = rc_tree(l, l->pos_slot[len < 4 ? len : 3], 6);
            if (slot < 4) {
                l->rep0 = slot;
            } else {
                int ndirect = (int)(slot >> 1) - 1;
                uint32_t dist = (2 | (slot & 1)) << ndirect;
                if (slot < 14) {
                    dist += rc_tree_rev(l, l->pos_special + dist - slot - 1, ndirect);
                } else {
                    dist += rc_direct(l, ndirect - 4) << 4;
                    dist += rc_tree_rev(l, l->align, 4);
                }
                l->rep0 = dist;
            }
            if (l->rep0 == 0xFFFFFFFFu) return fail(d, "xz: unexpected end marker");
        } else {
            if (d->hist == 0) return fail(d, "xz: damaged data");
            if (!rc_bit(l, &l->is_rep0[l->state])) {
                if (!rc_bit(l, &l->is_rep0_long[l->state][pos_state])) {
                    l->state = l->state < 7 ? 9 : 11;
                    if (d->hist <= l->rep0) return fail(d, "xz: damaged data");
                    wput(d, wback(d, l->rep0 + 1));
                    produced++;
                    pos++;
                    continue;
                }
            } else {
                uint32_t dist;
                if (!rc_bit(l, &l->is_rep1[l->state])) {
                    dist = l->rep1;
                } else {
                    if (!rc_bit(l, &l->is_rep2[l->state])) {
                        dist = l->rep2;
                    } else {
                        dist = l->rep3;
                        l->rep3 = l->rep2;
                    }
                    l->rep2 = l->rep1;
                }
                l->rep1 = l->rep0;
                l->rep0 = dist;
            }
            len = lzma_len_decode(l, &l->rep_len, pos_state);
            l->state = l->state < 7 ? 8 : 11;
        }
        len += 2;
        if (d->hist <= l->rep0) return fail(d, "xz: damaged data (distance beyond the start)");
        if (len > usize - produced) return fail(d, "xz: damaged data (match past the end of the chunk)");
        wcopy_counted(d, (size_t)l->rep0 + 1, len);
        produced += len;
        pos += len;
    }
    d->xz->pos = pos;
    return !l->overrun || fail(d, "xz: damaged data (chunk too short)");
}

static bool xz_varint(struct inbuf *b, uint64_t *v, int *used)
{
    uint64_t r = 0;
    for (int i = 0; i < 9; i++) {
        int c = in_get(b);
        if (c < 0) return false;
        (*used)++;
        r |= (uint64_t)(c & 0x7F) << (7 * i);
        if (!(c & 0x80)) { *v = r; return true; }
    }
    return false;
}

static bool xz_stream_header(struct decoder *d)
{
    struct xz *x = d->xz;
    uint8_t h[12];
    size_t n = in_read(&d->in, h, 12);
    if (n == 0 && x->streams > 0) { d->done = true; return true; }
    if (n < 12 || memcmp(h, "\xFD\x37\x7A\x58\x5A\x00", 6)) {
        if (x->streams > 0) {                                   /* zero padding after the last stream */
            d->done = true;
            return true;
        }
        return fail(d, "not an xz stream");
    }
    if (crc32_bytes(h + 6, 2) != (uint32_t)(h[8] | (h[9] << 8) | (h[10] << 16) | ((uint32_t)h[11] << 24)))
        return fail(d, "xz: damaged header");
    static const int check_sizes[16] = { 0, 4, 4, 4, 8, 8, 8, 16, 16, 16, 32, 32, 32, 64, 64, 64 };
    x->check_size = check_sizes[h[7] & 15];
    x->stage = 1;
    return true;
}

/* a block header, or the start of the index */
static bool xz_block_header(struct decoder *d)
{
    struct xz *x = d->xz;
    int sz = in_get(&d->in);
    if (sz < 0) return fail(d, "xz: unexpected end of data");
    if (sz == 0) {                                              /* the index */
        uint64_t nrec;
        int used = 0;
        if (!xz_varint(&d->in, &nrec, &used)) return fail(d, "xz: damaged index");
        for (uint64_t i = 0; i < nrec; i++) {
            uint64_t a, b;
            if (!xz_varint(&d->in, &a, &used) || !xz_varint(&d->in, &b, &used)) return fail(d, "xz: damaged index");
        }
        int pad = (4 - ((1 + used) & 3)) & 3;
        for (int i = 0; i < pad + 4; i++) if (in_get(&d->in) < 0) return fail(d, "xz: damaged index");
        x->stage = 3;
        return true;
    }
    size_t hsize = ((size_t)sz + 1) * 4;
    uint8_t hdr[1024];
    if (hsize > sizeof(hdr)) return fail(d, "xz: block header too large");
    hdr[0] = (uint8_t)sz;
    if (in_read(&d->in, hdr + 1, hsize - 1) != hsize - 1) return fail(d, "xz: unexpected end of data");
    if (crc32_bytes(hdr, hsize - 4) != (uint32_t)(hdr[hsize - 4] | (hdr[hsize - 3] << 8) | (hdr[hsize - 2] << 16) | ((uint32_t)hdr[hsize - 1] << 24)))
        return fail(d, "xz: damaged block header");
    uint8_t flags = hdr[1];
    size_t p = 2;
    int nfilters = (flags & 3) + 1;
    #define VARINT(out) do { uint64_t v_ = 0; int i_ = 0; for (;;) { if (p >= hsize - 4 || i_ >= 9) return fail(d, "xz: damaged block header"); \
        uint8_t c_ = hdr[p++]; v_ |= (uint64_t)(c_ & 0x7F) << (7 * i_++); if (!(c_ & 0x80)) break; } *(out) = v_; } while (0)
    uint64_t skipv;
    if (flags & 0x40) VARINT(&skipv);
    if (flags & 0x80) VARINT(&skipv);
    uint32_t dict = 0;
    for (int f = 0; f < nfilters; f++) {
        uint64_t id, psize;
        VARINT(&id);
        VARINT(&psize);
        if (id != 0x21 || f != nfilters - 1) return fail(d, "xz: this filter is not supported (only plain LZMA2)");
        if (psize != 1 || p >= hsize - 4) return fail(d, "xz: damaged block header");
        uint8_t db = hdr[p++];
        if (db > 40) return fail(d, "xz: damaged block header");
        dict = db == 40 ? 0xFFFFFFFFu : ((2u | (db & 1)) << (db / 2 + 11));
    }
    #undef VARINT
    if (dict > MAX_WINDOW) return fail(d, "xz: the dictionary is larger than this system allows");
    size_t need = MAX(dict, MIN_WINDOW);
    if (!d->win || d->wsize < need) {
        kfree(d->win);
        d->win = kmalloc(need);
        if (!d->win) return fail(d, "out of memory");
        d->wsize = need;
        d->wpos = 0;
        d->avail = 0;
    }
    d->hist = 0;
    x->pos = 0;
    x->dict_size = dict;
    x->need_dict_reset = x->need_props = true;
    x->blk_data = 0;
    x->stage = 2;
    return true;
}

/* the end of a block: padding up to a multiple of four bytes, then the integrity check */
static bool xz_block_end(struct decoder *d)
{
    struct xz *x = d->xz;
    int pad = (4 - (int)(x->blk_data & 3)) & 3;
    for (int i = 0; i < pad + x->check_size; i++) if (in_get(&d->in) < 0) return fail(d, "xz: unexpected end of data");
    x->stage = 1;
    return true;
}

/* one LZMA2 chunk of the current block */
static bool xz_chunk(struct decoder *d)
{
    struct xz *x = d->xz;
    struct lzma *l = &x->lz;
    int ctl = in_get(&d->in);
    if (ctl < 0) return fail(d, "xz: unexpected end of data");
    x->blk_data++;
    if (ctl == 0) return xz_block_end(d);
    if (ctl == 1 || ctl == 2) {                                     /* an uncompressed chunk */
        if (ctl == 1) { d->hist = 0; x->pos = 0; x->need_dict_reset = false; }
        else if (x->need_dict_reset) return fail(d, "xz: damaged data (missing dictionary reset)");
        int a = in_get(&d->in), b = in_get(&d->in);
        if (a < 0 || b < 0) return fail(d, "xz: unexpected end of data");
        size_t n = (((size_t)a << 8) | (size_t)b) + 1;
        x->blk_data += 2 + n;
        for (size_t i = 0; i < n; i++) {
            int c = in_get(&d->in);
            if (c < 0) return fail(d, "xz: unexpected end of data");
            wput(d, (uint8_t)c);
        }
        x->pos += n;
        return true;
    }
    if (ctl < 0x80) return fail(d, "xz: damaged data (bad chunk)");
    uint8_t hdr[4];
    if (in_read(&d->in, hdr, 4) != 4) return fail(d, "xz: unexpected end of data");
    x->blk_data += 4;
    size_t usize = ((size_t)(ctl & 0x1F) << 16) + ((size_t)hdr[0] << 8) + hdr[1] + 1;
    size_t csize = ((size_t)hdr[2] << 8) + hdr[3] + 1;
    if (ctl >= 0xE0) { d->hist = 0; x->pos = 0; x->need_dict_reset = false; }
    else if (x->need_dict_reset) return fail(d, "xz: damaged data (missing dictionary reset)");
    if (ctl >= 0xC0) {
        int props = in_get(&d->in);
        if (props < 0) return fail(d, "xz: unexpected end of data");
        x->blk_data++;
        if (props >= 9 * 5 * 5) return fail(d, "xz: damaged data (bad properties)");
        int lc = props % 9, rest = props / 9, lp = rest % 5, pb = rest / 5;
        if (lc + lp > 4) return fail(d, "xz: damaged data (bad properties)");
        size_t need = (size_t)0x300 << (lc + lp);
        if (need > l->literal_cap) {
            kfree(l->literal);
            l->literal = kmalloc(need * sizeof(uint16_t));
            if (!l->literal) return fail(d, "out of memory");
            l->literal_cap = need;
        }
        l->lc = lc; l->lp = lp; l->pb = pb;
        x->need_props = false;
    } else if (x->need_props) {
        return fail(d, "xz: damaged data (missing properties)");
    }
    if (ctl >= 0xA0) lzma_reset_state(l);
    if (!x->chunk) {
        x->chunk = kmalloc(65536 + 8);
        if (!x->chunk) return fail(d, "out of memory");
    }
    if (in_read(&d->in, x->chunk, csize) != csize) return fail(d, "xz: unexpected end of data");
    x->blk_data += csize;
    if (csize < 5) return fail(d, "xz: damaged data");
    l->p = x->chunk;
    l->end = x->chunk + csize;
    l->overrun = false;
    l->range = 0xFFFFFFFFu;
    l->code = 0;
    if (rc_byte(l) != 0) return fail(d, "xz: damaged data (bad range coder start)");
    for (int i = 0; i < 4; i++) l->code = (l->code << 8) | rc_byte(l);
    return lzma_decode_chunk(d, usize);
}

static bool xz_refill(struct decoder *d)
{
    struct xz *x = d->xz;
    for (;;) {
        if (d->avail) return true;
        switch (x->stage) {
        case 0:
            if (!xz_stream_header(d)) return false;
            if (d->done) return true;
            break;
        case 1:
            if (!xz_block_header(d)) return false;
            break;
        case 2:
            if (!xz_chunk(d)) return false;
            break;
        case 3: {
            uint8_t f[12];
            if (in_read(&d->in, f, 12) != 12 || memcmp(f + 10, "YZ", 2)) return fail(d, "xz: damaged stream footer");
            x->streams++;
            x->stage = 0;
            if (in_at_end(&d->in)) { d->done = true; return true; }
            break;
        }
        }
        if (d->failed) return false;
    }
}

/* ========================================================================
 * Zstandard
 * ====================================================================== */

struct fse_entry {
    uint16_t base;
    uint8_t symbol;
    uint8_t nbits;
};

struct fse_table {
    uint8_t log;
    uint16_t size;
    struct fse_entry e[1 << 9];
    bool valid;
};

struct huff_table {
    uint8_t maxbits;
    uint8_t sym[1 << 11];
    uint8_t nb[1 << 11];
    bool valid;
};

struct zs {
    int stage;                      /* 0 frame header, 1 blocks */
    size_t window;
    bool last_block, checksum;
    uint64_t rep[3];
    struct fse_table ll, of, ml;
    struct huff_table huf;
    uint8_t *block;                 /* compressed block */
    uint8_t *lits;                  /* decoded literals */
    size_t lits_cap;
    int frames;
};

/* a backward bitstream: bits are read from the end of the buffer towards its start */
struct bback {
    const uint8_t *p;
    size_t nbits;                   /* bits not read yet */
    bool overflow;
};

static bool bback_init(struct bback *b, const uint8_t *p, size_t len)
{
    b->overflow = false;
    if (!len || !p[len - 1]) return false;
    int hb = 7;
    while (!(p[len - 1] >> hb)) hb--;
    b->p = p;
    b->nbits = len * 8 - (8 - (size_t)hb);
    return true;
}

static inline uint64_t bback_peek(const struct bback *b, int n)           /* the next n bits without consuming */
{
    uint64_t v = 0;
    if (b->nbits >= (size_t)n) {
        size_t start = b->nbits - (size_t)n;
        for (int i = 0; i < n;) {
            size_t bit = start + (size_t)i;
            size_t byte = bit >> 3;
            int off = (int)(bit & 7);
            int take = MIN(8 - off, n - i);
            v |= (uint64_t)((b->p[byte] >> off) & ((1u << take) - 1)) << i;
            i += take;
        }
        return v;
    }
    /* near the start: what is left, padded with zeros below it */
    size_t have = b->nbits;
    for (size_t i = 0; i < have;) {
        size_t byte = i >> 3;
        int off = (int)(i & 7);
        int take = (int)MIN((size_t)(8 - off), have - i);
        v |= (uint64_t)((b->p[byte] >> off) & ((1u << take) - 1)) << i;
        i += (size_t)take;
    }
    return v << (n - (int)have);
}

static inline uint64_t bback_read(struct bback *b, int n)
{
    if (n == 0) return 0;
    uint64_t v = bback_peek(b, n);
    if (b->nbits >= (size_t)n) b->nbits -= (size_t)n;
    else { b->nbits = 0; b->overflow = true; }
    return v;
}

/* a forward bitstream (LSB first) for the FSE table descriptions */
struct bfwd {
    const uint8_t *p;
    size_t len, pos;                /* bit position */
};

static inline uint32_t bfwd_peek(const struct bfwd *b, int n)
{
    uint32_t v = 0;
    for (int i = 0; i < n; i++) {
        size_t bit = b->pos + (size_t)i;
        size_t byte = bit >> 3;
        if (byte < b->len) v |= (uint32_t)((b->p[byte] >> (bit & 7)) & 1) << i;
    }
    return v;
}

static const int16_t ll_default[36] = { 4, 3, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 1, 1, 1, 2, 2, 2, 2, 2, 2, 2, 2, 2, 3, 2, 1, 1, 1, 1, 1, -1, -1, -1, -1 };
static const int16_t ml_default[53] = { 1, 4, 3, 2, 2, 2, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, -1, -1, -1, -1, -1, -1, -1 };
static const int16_t of_default[29] = { 1, 1, 1, 1, 1, 1, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, -1, -1, -1, -1, -1 };

static const uint32_t ll_base[36] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 18, 20, 22, 24, 28, 32, 40, 48, 64, 128, 256, 512, 1024, 2048, 4096, 8192, 16384, 32768, 65536 };
static const uint8_t ll_bits[36] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 3, 3, 4, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };
static const uint32_t ml_base[53] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 37, 39, 41, 43, 47, 51, 59, 67, 83, 99, 131, 259, 515, 1027, 2051, 4099, 8195, 16387, 32771, 65539 };
static const uint8_t ml_bits[53] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 3, 3, 4, 4, 5, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };

static inline int hibit32(uint32_t v) { return 31 - __builtin_clz(v); }

/* build the decoding table from normalised counts (-1 = "less than one") */
static bool fse_build(struct fse_table *t, const int16_t *norm, int nsym, int log)
{
    if (log > 9) return false;
    uint32_t size = 1u << log;
    t->log = (uint8_t)log;
    t->size = (uint16_t)size;
    uint16_t next[256];
    uint32_t high = size - 1;
    for (int s = 0; s < nsym; s++) {
        if (norm[s] == -1) {
            t->e[high].symbol = (uint8_t)s;
            high--;
            next[s] = 1;
        } else {
            next[s] = (uint16_t)norm[s];
        }
    }
    uint32_t step = (size >> 1) + (size >> 3) + 3, mask = size - 1, pos = 0;
    for (int s = 0; s < nsym; s++) {
        for (int i = 0; i < norm[s]; i++) {
            t->e[pos].symbol = (uint8_t)s;
            do pos = (pos + step) & mask; while (pos > high);
        }
    }
    if (pos != 0) return false;
    for (uint32_t i = 0; i < size; i++) {
        uint8_t s = t->e[i].symbol;
        uint32_t ns = next[s]++;
        int nb = log - hibit32(ns);
        t->e[i].nbits = (uint8_t)nb;
        t->e[i].base = (uint16_t)((ns << nb) - size);
    }
    t->valid = true;
    return true;
}

/* read an FSE table description from a forward stream; returns the bytes used, or -1 */
static int fse_read(struct fse_table *t, const uint8_t *src, size_t len, int max_sym, int max_log)
{
    struct bfwd b = { src, len, 0 };
    int log = (int)bfwd_peek(&b, 4) + 5;
    b.pos += 4;
    if (log > max_log) return -1;
    int16_t norm[256];
    memset(norm, 0, sizeof(norm));
    int remaining = (1 << log) + 1, threshold = 1 << log, nbits = log + 1, sym = 0;
    bool prev0 = false;
    while (remaining > 1 && sym <= max_sym) {
        if (prev0) {
            int n0 = sym;
            while ((bfwd_peek(&b, 16)) == 0xFFFF) { n0 += 24; b.pos += 16; if (b.pos > len * 8 + 16) return -1; }
            while ((bfwd_peek(&b, 2)) == 3) { n0 += 3; b.pos += 2; }
            n0 += (int)bfwd_peek(&b, 2);
            b.pos += 2;
            if (n0 > max_sym + 1) return -1;
            while (sym < n0) norm[sym++] = 0;
            prev0 = false;
            if (sym > max_sym) break;
        }
        int max = (2 * threshold - 1) - remaining;
        int count;
        uint32_t bits = bfwd_peek(&b, nbits);
        if ((int)(bits & (uint32_t)(threshold - 1)) < max) {
            count = (int)(bits & (uint32_t)(threshold - 1));
            b.pos += (size_t)nbits - 1;
        } else {
            count = (int)(bits & (uint32_t)(2 * threshold - 1));
            if (count >= threshold) count -= max;
            b.pos += (size_t)nbits;
        }
        count--;
        remaining -= count < 0 ? -count : count;
        norm[sym++] = (int16_t)count;
        prev0 = count == 0;
        while (remaining < threshold) { nbits--; threshold >>= 1; }
        if (b.pos > len * 8) return -1;
    }
    if (remaining != 1) return -1;
    if (!fse_build(t, norm, sym, log)) return -1;
    return (int)((b.pos + 7) / 8);
}

static bool fse_rle(struct fse_table *t, uint8_t sym)
{
    t->log = 0;
    t->size = 1;
    t->e[0].symbol = sym;
    t->e[0].nbits = 0;
    t->e[0].base = 0;
    t->valid = true;
    return true;
}

/* Huffman: weights to a decoding table */
static bool huff_build(struct huff_table *h, const uint8_t *w, int n)         /* w[0..n-1], the last weight already filled in */
{
    uint32_t total = 0;
    int maxw = 0;
    for (int i = 0; i < n; i++) if (w[i]) { total += 1u << (w[i] - 1); if (w[i] > maxw) maxw = w[i]; }
    if (!total) return false;
    int maxbits = hibit32(total);                           /* the weights add up to exactly 2^maxbits */
    if (maxbits > 11 || (1u << maxbits) != total) return false;
    h->maxbits = (uint8_t)maxbits;
    uint32_t start[13];
    memset(start, 0, sizeof(start));
    uint32_t cnt[13] = { 0 };
    for (int i = 0; i < n; i++) if (w[i]) cnt[w[i]]++;
    uint32_t run = 0;
    for (int wt = 1; wt <= maxbits; wt++) { start[wt] = run; run += cnt[wt] << (wt - 1); }
    if (run != (1u << maxbits)) return false;
    for (int i = 0; i < n; i++) {
        int wt = w[i];
        if (!wt) continue;
        uint32_t span = 1u << (wt - 1);
        for (uint32_t k = 0; k < span; k++) { h->sym[start[wt] + k] = (uint8_t)i; h->nb[start[wt] + k] = (uint8_t)(maxbits + 1 - wt); }
        start[wt] += span;
    }
    h->valid = true;
    return true;
}

/* the Huffman tree description at the start of a compressed literals section; returns bytes used or -1 */
static int huff_read(struct huff_table *h, const uint8_t *src, size_t len)
{
    if (!len) return -1;
    int hdr = src[0];
    uint8_t w[256];
    int n;
    int used;
    if (hdr >= 128) {
        n = hdr - 127;
        used = 1 + (n + 1) / 2;
        if ((size_t)used > len) return -1;
        for (int i = 0; i < n; i++) w[i] = (i & 1) ? (src[1 + i / 2] & 15) : (src[1 + i / 2] >> 4);
    } else {
        used = 1 + hdr;
        if ((size_t)used > len || !hdr) return -1;
        struct fse_table t;
        int fl = fse_read(&t, src + 1, (size_t)hdr, 255, 6);
        if (fl < 0 || fl > hdr) return -1;
        struct bback b;
        if (!bback_init(&b, src + 1 + fl, (size_t)(hdr - fl))) return -1;
        uint32_t s1 = (uint32_t)bback_read(&b, t.log), s2 = (uint32_t)bback_read(&b, t.log);
        n = 0;
        for (;;) {
            if (n >= 255) return -1;
            w[n++] = t.e[s1].symbol;
            s1 = t.e[s1].base + (uint32_t)bback_read(&b, t.e[s1].nbits);
            if (b.overflow) { w[n++] = t.e[s2].symbol; break; }
            if (n >= 255) return -1;
            w[n++] = t.e[s2].symbol;
            s2 = t.e[s2].base + (uint32_t)bback_read(&b, t.e[s2].nbits);
            if (b.overflow) { w[n++] = t.e[s1].symbol; break; }
        }
    }
    /* the last weight fills the table up to a power of two */
    uint32_t total = 0;
    for (int i = 0; i < n; i++) if (w[i]) total += 1u << (w[i] - 1);
    if (!total) return -1;
    int maxbits = hibit32(total) + 1;
    uint32_t rest = (1u << maxbits) - total;
    if (!rest || (rest & (rest - 1))) return -1;
    if (n >= 256) return -1;
    w[n] = (uint8_t)(hibit32(rest) + 1);
    n++;
    for (int i = 0; i < n; i++) if (w[i] > 11) return -1;
    if (!huff_build(h, w, n)) return -1;
    return used;
}

/* decode `count` symbols from one backward Huffman stream */
static bool huff_stream(const struct huff_table *h, const uint8_t *src, size_t len, uint8_t *out, size_t count)
{
    struct bback b;
    if (!bback_init(&b, src, len)) return false;
    for (size_t i = 0; i < count; i++) {
        uint32_t idx = (uint32_t)bback_peek(&b, h->maxbits);
        out[i] = h->sym[idx];
        int nb = h->nb[idx];
        if (b.nbits < (size_t)nb) return false;
        b.nbits -= (size_t)nb;
    }
    return b.nbits == 0;
}

/* the literals section of a block; returns the bytes it occupies, or -1 */
static long zs_literals(struct decoder *d, const uint8_t *src, size_t len, size_t *lit_len)
{
    struct zs *z = d->zs;
    if (len < 1) return -1;
    int type = src[0] & 3, sf = (src[0] >> 2) & 3;
    size_t regen, comp = 0;
    int hsize;
    if (type < 2) {
        if (sf == 0 || sf == 2) { regen = src[0] >> 3; hsize = 1; }
        else if (sf == 1) { if (len < 2) return -1; regen = (size_t)(src[0] >> 4) | ((size_t)src[1] << 4); hsize = 2; }
        else { if (len < 3) return -1; regen = (size_t)(src[0] >> 4) | ((size_t)src[1] << 4) | ((size_t)src[2] << 12); hsize = 3; }
    } else {
        if (sf <= 1) {
            if (len < 3) return -1;
            uint32_t v = (uint32_t)src[0] | ((uint32_t)src[1] << 8) | ((uint32_t)src[2] << 16);
            regen = (v >> 4) & 0x3FF; comp = (v >> 14) & 0x3FF; hsize = 3;
        } else if (sf == 2) {
            if (len < 4) return -1;
            uint32_t v = (uint32_t)src[0] | ((uint32_t)src[1] << 8) | ((uint32_t)src[2] << 16) | ((uint32_t)src[3] << 24);
            regen = (v >> 4) & 0x3FFF; comp = (v >> 18) & 0x3FFF; hsize = 4;
        } else {
            if (len < 5) return -1;
            uint64_t v = (uint64_t)src[0] | ((uint64_t)src[1] << 8) | ((uint64_t)src[2] << 16) | ((uint64_t)src[3] << 24) | ((uint64_t)src[4] << 32);
            regen = (size_t)((v >> 4) & 0x3FFFF); comp = (size_t)((v >> 22) & 0x3FFFF); hsize = 5;
        }
    }
    if (regen > 131072) return -1;
    if (regen + 32 > z->lits_cap) {
        kfree(z->lits);
        z->lits_cap = 131072 + 64;
        z->lits = kmalloc(z->lits_cap);
        if (!z->lits) return -1;
    }
    *lit_len = regen;
    if (type == 0) {
        if (len < (size_t)hsize + regen) return -1;
        memcpy(z->lits, src + hsize, regen);
        return (long)hsize + (long)regen;
    }
    if (type == 1) {
        if (len < (size_t)hsize + 1) return -1;
        memset(z->lits, src[hsize], regen);
        return hsize + 1;
    }
    if (len < (size_t)hsize + comp) return -1;
    const uint8_t *p = src + hsize;
    size_t left = comp;
    if (type == 2) {
        int u = huff_read(&z->huf, p, left);
        if (u < 0) return -1;
        p += u;
        left -= (size_t)u;
    } else if (!z->huf.valid) {
        return -1;
    }
    if (sf == 0) {
        if (!huff_stream(&z->huf, p, left, z->lits, regen)) return -1;
    } else {
        if (left < 6) return -1;
        size_t s1 = p[0] | (p[1] << 8), s2 = p[2] | (p[3] << 8), s3 = p[4] | (p[5] << 8);
        if (s1 + s2 + s3 + 6 > left) return -1;
        size_t s4 = left - 6 - s1 - s2 - s3;
        size_t each = (regen + 3) / 4;
        if (each * 3 > regen) return -1;
        const uint8_t *q = p + 6;
        if (!huff_stream(&z->huf, q, s1, z->lits, each)) return -1;
        if (!huff_stream(&z->huf, q + s1, s2, z->lits + each, each)) return -1;
        if (!huff_stream(&z->huf, q + s1 + s2, s3, z->lits + 2 * each, each)) return -1;
        if (!huff_stream(&z->huf, q + s1 + s2 + s3, s4, z->lits + 3 * each, regen - 3 * each)) return -1;
    }
    return (long)hsize + (long)comp;
}

/* the sequences section; executes them against the literals, writing into the window */
static bool zs_sequences(struct decoder *d, const uint8_t *src, size_t len, size_t lit_len)
{
    struct zs *z = d->zs;
    const uint8_t *lits = z->lits;
    size_t lp = 0;
    if (!len) return fail(d, "zstd: damaged block");
    size_t nseq;
    size_t pos = 0;
    int b0 = src[pos++];
    if (b0 == 0) {
        for (size_t i = 0; i < lit_len; i++) wput(d, lits[i]);
        return true;
    }
    if (b0 < 128) nseq = (size_t)b0;
    else if (b0 < 255) { if (len < 2) return fail(d, "zstd: damaged block"); nseq = (((size_t)b0 - 128) << 8) + src[pos++]; }
    else { if (len < 3) return fail(d, "zstd: damaged block"); nseq = (size_t)src[pos] + ((size_t)src[pos + 1] << 8) + 0x7F00; pos += 2; }
    if (pos >= len) return fail(d, "zstd: damaged block");
    int modes = src[pos++];
    int mll = (modes >> 6) & 3, mof = (modes >> 4) & 3, mml = (modes >> 2) & 3;
    struct { int mode; struct fse_table *t; const int16_t *def; int ndef, deflog, maxsym, maxlog; } tabs[3] = {
        { mll, &z->ll, ll_default, 36, 6, 35, 9 },
        { mof, &z->of, of_default, 29, 5, 31, 8 },
        { mml, &z->ml, ml_default, 53, 6, 52, 9 },
    };
    for (int i = 0; i < 3; i++) {
        if (tabs[i].mode == 0) {
            if (!fse_build(tabs[i].t, tabs[i].def, tabs[i].ndef, tabs[i].deflog)) return fail(d, "zstd: internal table error");
        } else if (tabs[i].mode == 1) {
            if (pos >= len) return fail(d, "zstd: damaged block");
            fse_rle(tabs[i].t, src[pos++]);
        } else if (tabs[i].mode == 2) {
            int u = fse_read(tabs[i].t, src + pos, len - pos, tabs[i].maxsym, tabs[i].maxlog);
            if (u < 0) return fail(d, "zstd: damaged block (sequence table)");
            pos += (size_t)u;
        } else if (!tabs[i].t->valid) {
            return fail(d, "zstd: damaged block (no table to repeat)");
        }
    }
    struct bback b;
    if (!bback_init(&b, src + pos, len - pos)) return fail(d, "zstd: damaged block (sequence stream)");
    uint32_t sll = (uint32_t)bback_read(&b, z->ll.log), sof = (uint32_t)bback_read(&b, z->of.log), sml = (uint32_t)bback_read(&b, z->ml.log);
    for (size_t i = 0; i < nseq; i++) {
        uint8_t ofc = z->of.e[sof].symbol, mlc = z->ml.e[sml].symbol, llc = z->ll.e[sll].symbol;
        if (ofc > 31 || mlc > 52 || llc > 35) return fail(d, "zstd: damaged block");
        uint64_t offv = ((uint64_t)1 << ofc) + bback_read(&b, ofc);
        uint32_t mlen = ml_base[mlc] + (uint32_t)bback_read(&b, ml_bits[mlc]);
        uint32_t llen = ll_base[llc] + (uint32_t)bback_read(&b, ll_bits[llc]);
        if (i + 1 < nseq) {
            sll = z->ll.e[sll].base + (uint32_t)bback_read(&b, z->ll.e[sll].nbits);
            sml = z->ml.e[sml].base + (uint32_t)bback_read(&b, z->ml.e[sml].nbits);
            sof = z->of.e[sof].base + (uint32_t)bback_read(&b, z->of.e[sof].nbits);
        }
        if (b.overflow) return fail(d, "zstd: damaged block (sequence stream)");
        uint64_t offset;
        if (offv > 3) {
            offset = offv - 3;
            z->rep[2] = z->rep[1];
            z->rep[1] = z->rep[0];
            z->rep[0] = offset;
        } else {
            uint64_t idx = offv - 1 + (llen == 0 ? 1 : 0);
            if (idx == 0) {
                offset = z->rep[0];
            } else {
                if (idx == 1) offset = z->rep[1];
                else if (idx == 2) offset = z->rep[2];
                else offset = z->rep[0] - 1;
                if (idx >= 2) z->rep[2] = z->rep[1];
                z->rep[1] = z->rep[0];
                z->rep[0] = offset;
            }
        }
        if (lp + llen > lit_len) return fail(d, "zstd: damaged block (literals)");
        for (uint32_t k = 0; k < llen; k++) wput(d, lits[lp + k]);
        lp += llen;
        if (offset == 0 || offset > d->hist) return fail(d, "zstd: damaged block (offset beyond the start)");
        wcopy_counted(d, (size_t)offset, mlen);
    }
    for (size_t k = lp; k < lit_len; k++) wput(d, lits[k]);
    if (b.nbits != 0) return fail(d, "zstd: damaged block (sequence stream not used up)");
    return true;
}

static bool zs_frame_header(struct decoder *d)
{
    struct zs *z = d->zs;
    uint8_t h[18];
    int c = in_get(&d->in);
    if (c < 0) {
        if (z->frames > 0) { d->done = true; return true; }
        return fail(d, "not a zstd stream");
    }
    h[0] = (uint8_t)c;
    if (in_read(&d->in, h + 1, 3) != 3) return fail(d, "zstd: unexpected end of data");
    uint32_t magic = (uint32_t)h[0] | ((uint32_t)h[1] << 8) | ((uint32_t)h[2] << 16) | ((uint32_t)h[3] << 24);
    if ((magic & 0xFFFFFFF0u) == 0x184D2A50u) {                          /* a skippable frame */
        uint8_t sz[4];
        if (in_read(&d->in, sz, 4) != 4) return fail(d, "zstd: unexpected end of data");
        uint32_t n = (uint32_t)sz[0] | ((uint32_t)sz[1] << 8) | ((uint32_t)sz[2] << 16) | ((uint32_t)sz[3] << 24);
        while (n--) if (in_get(&d->in) < 0) return fail(d, "zstd: unexpected end of data");
        return true;
    }
    if (magic != 0xFD2FB528u) return fail(d, "not a zstd stream");
    int fhd = in_get(&d->in);
    if (fhd < 0) return fail(d, "zstd: unexpected end of data");
    int fcs_flag = fhd >> 6, single = (fhd >> 5) & 1, dict_flag = fhd & 3;
    z->checksum = (fhd >> 2) & 1;
    size_t window = 0;
    if (!single) {
        int wd = in_get(&d->in);
        if (wd < 0) return fail(d, "zstd: unexpected end of data");
        size_t base = (size_t)1 << (10 + (wd >> 3));
        window = base + (base / 8) * (size_t)(wd & 7);
    }
    static const int dict_sizes[4] = { 0, 1, 2, 4 };
    for (int i = 0; i < dict_sizes[dict_flag]; i++) if (in_get(&d->in) < 0) return fail(d, "zstd: unexpected end of data");
    int fcs_size = fcs_flag == 0 ? (single ? 1 : 0) : fcs_flag == 1 ? 2 : fcs_flag == 2 ? 4 : 8;
    uint64_t fcs = 0;
    for (int i = 0; i < fcs_size; i++) {
        int b = in_get(&d->in);
        if (b < 0) return fail(d, "zstd: unexpected end of data");
        fcs |= (uint64_t)b << (8 * i);
    }
    if (single) window = (size_t)fcs;
    if (window > MAX_WINDOW) return fail(d, "zstd: the window is larger than this system allows");
    size_t need = MAX(window, MIN_WINDOW);
    if (!d->win || d->wsize < need) {
        kfree(d->win);
        d->win = kmalloc(need);
        if (!d->win) return fail(d, "out of memory");
        d->wsize = need;
        d->wpos = 0;
    }
    z->window = window;
    z->rep[0] = 1; z->rep[1] = 4; z->rep[2] = 8;
    z->ll.valid = z->of.valid = z->ml.valid = z->huf.valid = false;
    d->hist = 0;
    z->stage = 1;
    return true;
}

static bool zs_block(struct decoder *d)
{
    struct zs *z = d->zs;
    uint8_t h[3];
    if (in_read(&d->in, h, 3) != 3) return fail(d, "zstd: unexpected end of data");
    uint32_t v = (uint32_t)h[0] | ((uint32_t)h[1] << 8) | ((uint32_t)h[2] << 16);
    z->last_block = v & 1;
    int type = (v >> 1) & 3;
    size_t size = v >> 3;
    if (size > 131072 + 1024 && type != 1) return fail(d, "zstd: damaged block");
    if (type == 0) {
        for (size_t i = 0; i < size; i++) {
            int c = in_get(&d->in);
            if (c < 0) return fail(d, "zstd: unexpected end of data");
            wput(d, (uint8_t)c);
        }
    } else if (type == 1) {
        int c = in_get(&d->in);
        if (c < 0) return fail(d, "zstd: unexpected end of data");
        if (size > 131072) return fail(d, "zstd: damaged block");
        for (size_t i = 0; i < size; i++) wput(d, (uint8_t)c);
    } else if (type == 2) {
        if (!z->block) {
            z->block = kmalloc(131072 + 2048);
            if (!z->block) return fail(d, "out of memory");
        }
        if (in_read(&d->in, z->block, size) != size) return fail(d, "zstd: unexpected end of data");
        size_t lit_len;
        long used = zs_literals(d, z->block, size, &lit_len);
        if (used < 0) return fail(d, "zstd: damaged block (literals)");
        if (!zs_sequences(d, z->block + used, size - (size_t)used, lit_len)) return false;
    } else {
        return fail(d, "zstd: damaged block");
    }
    if (z->last_block) {
        if (z->checksum) for (int i = 0; i < 4; i++) if (in_get(&d->in) < 0) return fail(d, "zstd: unexpected end of data");
        z->frames++;
        z->stage = 0;
        if (in_at_end(&d->in)) d->done = true;
    }
    return true;
}

static bool zs_refill(struct decoder *d)
{
    struct zs *z = d->zs;
    while (!d->avail && !d->done) {
        if (z->stage == 0) { if (!zs_frame_header(d)) return false; }
        else if (!zs_block(d)) return false;
    }
    return true;
}

/* ========================================================================
 * the public side
 * ====================================================================== */

int decoder_sniff(const uint8_t *m, size_t n)
{
    if (n >= 2 && m[0] == 0x1F && m[1] == 0x8B) return DEC_GZIP;
    if (n >= 6 && !memcmp(m, "\xFD\x37\x7A\x58\x5A\x00", 6)) return DEC_XZ;
    if (n >= 4 && m[0] == 0x28 && m[1] == 0xB5 && m[2] == 0x2F && m[3] == 0xFD) return DEC_ZSTD;
    return DEC_NONE;
}

struct pushback {
    struct dsrc *src;
    uint8_t head[8];
    size_t hn, hp;
};

static long pb_read(void *ctx, void *buf, size_t n)
{
    struct pushback *p = ctx;
    if (p->hp < p->hn) {
        size_t c = MIN(n, p->hn - p->hp);
        memcpy(buf, p->head + p->hp, c);
        p->hp += c;
        return (long)c;
    }
    return p->src->read(p->src->ctx, buf, n);
}

struct decoder *decoder_open(int kind, struct dsrc *src)
{
    struct decoder *d = kzalloc(sizeof(*d));
    if (!d) return NULL;
    d->in.src = src;
    if (kind == DEC_AUTO) {
        /* look at the first bytes, then give them back to the stream */
        struct pushback *pb = kzalloc(sizeof(*pb));
        struct dsrc *wrap = kzalloc(sizeof(*wrap));
        if (!pb || !wrap) { kfree(pb); kfree(wrap); kfree(d); return NULL; }
        pb->src = src;
        while (pb->hn < sizeof(pb->head)) {                         /* a source may hand out a byte at a time */
            long n = src->read(src->ctx, pb->head + pb->hn, sizeof(pb->head) - pb->hn);
            if (n <= 0) break;
            pb->hn += (size_t)n;
        }
        kind = decoder_sniff(pb->head, pb->hn);
        wrap->read = pb_read;
        wrap->ctx = pb;
        d->in.src = wrap;
        if (kind == DEC_NONE) { strlcpy(d->error, "not a compressed stream", sizeof(d->error)); d->failed = true; d->kind = DEC_NONE; return d; }
    }
    d->kind = kind;
    switch (kind) {
    case DEC_GZIP:
        d->wsize = 131072 + 1024;
        d->win = kmalloc(d->wsize);
        d->gz = kzalloc(sizeof(*d->gz));
        if (!d->win || !d->gz) { decoder_close(d); return NULL; }
        break;
    case DEC_XZ:
        d->xz = kzalloc(sizeof(*d->xz));
        if (!d->xz) { decoder_close(d); return NULL; }
        break;
    case DEC_ZSTD:
        d->zs = kzalloc(sizeof(*d->zs));
        if (!d->zs) { decoder_close(d); return NULL; }
        break;
    default:
        decoder_close(d);
        return NULL;
    }
    return d;
}

long decoder_read(struct decoder *d, void *buf, size_t n)
{
    if (!n) return 0;
    while (!d->avail) {
        if (d->failed) return -1;
        if (d->done) return 0;
        bool ok;
        switch (d->kind) {
        case DEC_GZIP: ok = gz_refill(d); break;
        case DEC_XZ: ok = xz_refill(d); break;
        case DEC_ZSTD: ok = zs_refill(d); break;
        default: ok = fail(d, "no decoder");
        }
        if (!ok) return -1;
        if (d->in.err) { fail(d, "read error on the compressed data"); return -1; }
    }
    size_t c = MIN(n, d->avail);
    size_t start = d->wpos >= d->avail ? d->wpos - d->avail : d->wpos + d->wsize - d->avail;
    size_t first = MIN(c, d->wsize - start);
    memcpy(buf, d->win + start, first);
    if (c > first) memcpy((uint8_t *)buf + first, d->win, c - first);
    d->avail -= c;
    return (long)c;
}

const char *decoder_error(const struct decoder *d) { return d->failed ? d->error : ""; }
uint64_t decoder_total_out(const struct decoder *d) { return d->total; }

void decoder_close(struct decoder *d)
{
    if (!d) return;
    if (d->gz) kfree(d->gz);
    if (d->xz) { kfree(d->xz->lz.literal); kfree(d->xz->chunk); kfree(d->xz); }
    if (d->zs) { kfree(d->zs->block); kfree(d->zs->lits); kfree(d->zs); }
    if (d->in.src && d->in.src->read == pb_read) {
        kfree(d->in.src->ctx);
        kfree(d->in.src);
    }
    kfree(d->win);
    kfree(d);
}

static long mem_read(void *ctx, void *buf, size_t n)
{
    struct dsrc_mem *m = ctx;
    size_t c = MIN(n, m->n - m->pos);
    memcpy(buf, m->p + m->pos, c);
    m->pos += c;
    return (long)c;
}

void dsrc_from_memory(struct dsrc *s, struct dsrc_mem *m, const void *data, size_t n)
{
    m->p = data;
    m->n = n;
    m->pos = 0;
    s->read = mem_read;
    s->ctx = m;
}

uint8_t *decompress_alloc(int kind, const void *data, size_t n, size_t *out_len, size_t max, char *err, size_t errn)
{
    struct dsrc src;
    struct dsrc_mem mem;
    dsrc_from_memory(&src, &mem, data, n);
    struct decoder *d = decoder_open(kind, &src);
    if (!d) { if (err) strlcpy(err, "out of memory", errn); return NULL; }
    size_t cap = n * 4 + 4096, len = 0;
    uint8_t *out = kmalloc(cap + 1);
    while (out) {
        if (len == cap) {
            if (cap >= max) { if (err) strlcpy(err, "the result is larger than allowed", errn); kfree(out); out = NULL; break; }
            size_t ncap = MIN(cap * 2, max);
            uint8_t *bigger = kmalloc(ncap + 1);
            if (!bigger) { kfree(out); out = NULL; break; }
            memcpy(bigger, out, len);
            kfree(out);
            out = bigger;
            cap = ncap;
        }
        long r = decoder_read(d, out + len, cap - len);
        if (r < 0) { if (err) strlcpy(err, decoder_error(d), errn); kfree(out); out = NULL; break; }
        if (r == 0) break;
        len += (size_t)r;
    }
    decoder_close(d);
    if (!out) return NULL;
    out[len] = 0;
    if (out_len) *out_len = len;
    return out;
}
