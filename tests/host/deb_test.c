/* Load real Packages files, search them and work out dependencies: deb_test <Packages.xz>... -- <package>... */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <deb.h>

void *kmalloc(size_t n) { return malloc(n ? n : 1); }
void *kzalloc(size_t n) { return calloc(1, n ? n : 1); }
void kfree(void *p) { free(p); }
void *krealloc(void *p, size_t n) { return realloc(p, n); }
size_t strlcpy(char *d, const char *s, size_t n) { size_t l = strlen(s); if (n) { size_t c = l < n - 1 ? l : n - 1; memcpy(d, s, c); d[c] = 0; } return l; }
size_t strlcat(char *d, const char *s, size_t n) { size_t dl = strlen(d); if (dl >= n) return dl + strlen(s); return dl + strlcpy(d + dl, s, n - dl); }

static long file_read(void *ctx, void *buf, size_t n) { return (long)fread(buf, 1, n, ctx); }
struct dec_src { struct decoder *d; };
static long dec_read(void *ctx, void *buf, size_t n) { struct dec_src *s = ctx; long r = decoder_read(s->d, buf, n); return r; }

static bool assumed(const char *name)
{
    static const char *list[] = { "dpkg", "debconf", "debianutils", "base-files", "bash", "coreutils", "perl-base", "tar", "sed", "grep", "init-system-helpers", "passwd", "util-linux", NULL };
    for (int i = 0; list[i]; i++) if (!strcmp(name, list[i])) return true;
    return false;
}
static bool installed(const char *name, char *v, size_t n) { return false; }

int main(int argc, char **argv)
{
    int i = 1, repo = 0;
    struct deb_hooks h = { installed, assumed };
    clock_t t0 = clock();
    for (; i < argc && strcmp(argv[i], "--"); i++) {
        FILE *f = fopen(argv[i], "rb");
        struct dsrc raw = { file_read, f };
        struct decoder *d = decoder_open(DEC_AUTO, &raw);
        struct dec_src ds = { d };
        struct dsrc plain = { dec_read, &ds };
        int n = deb_index_load(&plain, repo);
        printf("%s: %d packages\n", argv[i], n);
        deb_index_set_repo_name(repo, "ubuntu");
        decoder_close(d);
        fclose(f);
    }
    printf("index: %d packages in %.2f s\n", deb_index_count(), (double)(clock() - t0) / CLOCKS_PER_SEC);
    for (i++; i < argc; i++) {
        if (!strncmp(argv[i], "search:", 7)) {
            struct deb_brief b[12];
            int n = deb_index_search(argv[i] + 7, b, 12, &h);
            printf("== search '%s': %d\n", argv[i] + 7, n);
            for (int k = 0; k < n; k++) printf("   %-28s %-18s %s\n", b[k].name, b[k].version, b[k].desc);
            continue;
        }
        struct deb_plan plan;
        bool ok = deb_resolve(argv[i], &h, &plan);
        printf("== %s: %s, %d package(s), download %.1f MB, installed %.1f MB%s%s\n", argv[i], ok ? "ok" : "FAILED", plan.n,
               (double)plan.download / 1048576, (double)plan.installed_kb / 1024, plan.error[0] ? "  -- " : "", plan.error);
        for (int k = 0; k < plan.n && getenv("LIST"); k++) printf("   %s %s\n", plan.steps[k].name, plan.steps[k].version);
        deb_plan_free(&plan);
    }
    return 0;
}
