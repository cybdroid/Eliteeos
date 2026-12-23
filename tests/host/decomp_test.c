/* Decompress a file with the kernel's gzip, xz or zstd decoder and write the result: decomp_test <in> <out> [chunk] */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <decomp.h>

void *kmalloc(size_t n) { return malloc(n ? n : 1); }
void *kzalloc(size_t n) { return calloc(1, n ? n : 1); }
void kfree(void *p) { free(p); }
size_t strlcpy(char *d, const char *s, size_t n) { size_t l = strlen(s); if (n) { size_t c = l < n - 1 ? l : n - 1; memcpy(d, s, c); d[c] = 0; } return l; }

static long file_read(void *ctx, void *buf, size_t n)
{
    static size_t step = 0;
    if (!step) { const char *e = getenv("STEP"); step = e ? (size_t)atoi(e) : 1u << 30; }
    return (long)fread(buf, 1, n < step ? n : step, ctx);       /* STEP=7 hands the decoder tiny reads */
}

int main(int argc, char **argv)
{
    FILE *in = fopen(argv[1], "rb"), *out = fopen(argv[2], "wb");
    if (!in || !out) { perror("open"); return 2; }
    struct dsrc src = { file_read, in };
    struct decoder *d = decoder_open(DEC_AUTO, &src);
    if (!d) { fprintf(stderr, "no decoder\n"); return 2; }
    size_t chunk = argc > 3 ? (size_t)atoi(argv[3]) : 65536;
    char *buf = malloc(chunk);
    for (;;) {
        long n = decoder_read(d, buf, chunk);
        if (n < 0) { fprintf(stderr, "error: %s (after %lu bytes)\n", decoder_error(d), (unsigned long)decoder_total_out(d)); return 1; }
        if (n == 0) break;
        fwrite(buf, 1, (size_t)n, out);
    }
    decoder_close(d);
    fclose(out);
    return 0;
}
