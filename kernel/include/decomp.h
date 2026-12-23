#ifndef ZENITH_DECOMP_H
#define ZENITH_DECOMP_H

#include <kernel.h>

/*
 * Streaming decompression: gzip, xz (LZMA2) and Zstandard. A decoder pulls compressed bytes from a source as it needs
 * them and hands out decompressed bytes in pieces, so archives much larger than memory can be unpacked.
 */
struct dsrc {
    long (*read)(void *ctx, void *buf, size_t n);       /* bytes read (> 0), 0 at the end, < 0 on error */
    void *ctx;
};

enum { DEC_NONE, DEC_GZIP, DEC_XZ, DEC_ZSTD, DEC_AUTO };

struct decoder;

int  decoder_sniff(const uint8_t *magic, size_t n);                    /* DEC_* from the first bytes, DEC_NONE if unknown */
struct decoder *decoder_open(int kind, struct dsrc *src);              /* NULL on out of memory */
long decoder_read(struct decoder *d, void *buf, size_t n);             /* bytes (> 0), 0 at the end, < 0 on error */
const char *decoder_error(const struct decoder *d);
uint64_t decoder_total_out(const struct decoder *d);
void decoder_close(struct decoder *d);

/* a source reading from memory */
struct dsrc_mem {
    const uint8_t *p;
    size_t n, pos;
};
void dsrc_from_memory(struct dsrc *s, struct dsrc_mem *m, const void *data, size_t n);

/* decompress a whole buffer: kmalloc'd result (NUL terminated), NULL on failure or when larger than max */
uint8_t *decompress_alloc(int kind, const void *data, size_t n, size_t *out_len, size_t max, char *err, size_t errn);

#endif
