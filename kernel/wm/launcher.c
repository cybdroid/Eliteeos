/*
 * Application launchers: one small .zapp file per app, in
 * /usr/share/applications (system-wide, also where the store installs) and
 * ~/.local/share/applications:
 *
 *     name=Terminal
 *     name[de]=Terminal            (optional per-language names)
 *     comment=Command line shell
 *     icon=terminal                (a built-in icon name, or the path of a picture)
 *     exec=@terminal               (a built-in app), /apps/foo/bin/foo --arg, or !command for
 *                                  a program that runs in a terminal window
 *     category=System
 *
 * The start menu, the desktop and the taskbar are built from these files, so
 * installing or removing an app is nothing more than adding or deleting one.
 */
#include <wm.h>
#include <vfs.h>
#include <mm.h>
#include <sched.h>
#include <sys.h>
#include <abi.h>
#include <compat.h>

#define MAX_LAUNCHERS 256

static struct launcher *list;
static int nlist;

static int cmp_name(const void *a, const void *b)
{
    return strcasecmp(((const struct launcher *)a)->name, ((const struct launcher *)b)->name);
}

static void load_dir(const char *dir)
{
    struct vfs_dirent de;
    for (int i = 0; nlist < MAX_LAUNCHERS && vfs_readdir(dir, i, &de) == 0; i++) {
        size_t l = strlen(de.name);
        if (l < 6 || strcmp(de.name + l - 5, ".zapp")) continue;
        char path[VFS_PATH_MAX];
        snprintf(path, sizeof(path), "%s/%s", dir, de.name);
        struct conf c;
        conf_init(&c);
        if (conf_load(&c, path)) {
            const char *exec = conf_get(&c, "exec", "");
            if (*exec) {
                struct launcher *e = &list[nlist++];
                memset(e, 0, sizeof(*e));
                strlcpy(e->id, de.name, MIN(l - 4, sizeof(e->id)));
                char key[24];
                snprintf(key, sizeof(key), "name[%s]", i18n_current());
                strlcpy(e->name, conf_get(&c, key, conf_get(&c, "name", e->id)), sizeof(e->name));
                snprintf(key, sizeof(key), "comment[%s]", i18n_current());
                strlcpy(e->desc, conf_get(&c, key, conf_get(&c, "comment", "")), sizeof(e->desc));
                strlcpy(e->exec, exec, sizeof(e->exec));
                strlcpy(e->category, conf_get(&c, "category", "Other"), sizeof(e->category));
                const char *ic = conf_get(&c, "icon", "app");
                e->icon = ic[0] == '/' ? icon_from_file(ic) : icon_by_name(ic);
                if (!e->icon) e->icon = ICON_APP;
                e->builtin = exec[0] == '@';
            }
        }
        conf_free(&c);
    }
}

void launchers_reload(void)
{
    if (!list) list = kzalloc(MAX_LAUNCHERS * sizeof(*list));
    if (!list) return;
    nlist = 0;
    load_dir("/usr/share/applications");
    load_dir("/opt/share/applications");                      /* what the store installed */
    char p[VFS_PATH_MAX];
    if (session_path(".local/share/applications", p, sizeof(p))) load_dir(p);
    qsort(list, (size_t)nlist, sizeof(*list), cmp_name);
}

int launchers_count(void) { return nlist; }
const struct launcher *launcher_get(int i) { return i >= 0 && i < nlist ? &list[i] : NULL; }

const struct launcher *launcher_find(const char *id)
{
    for (int i = 0; i < nlist; i++)
        if (!strcmp(list[i].id, id)) return &list[i];
    return NULL;
}

/* the file behind a program name: the system's own programs first, then what packages installed */
static bool find_program(const char *name, char *path, size_t n)
{
    struct vfs_stat st;
    if (strchr(name, '/')) {
        char mapped[VFS_PATH_MAX];
        if (!vfs_stat(name, &st)) strlcpy(path, name, n);
        else strlcpy(path, compat_map(name, mapped, sizeof(mapped)), n);
        return !vfs_stat(path, &st) && st.type == VN_FILE;
    }
    static const char *dirs[] = { "/bin", COMPAT_ROOT "/usr/local/bin", COMPAT_ROOT "/usr/bin", COMPAT_ROOT "/usr/sbin",
                                  COMPAT_ROOT "/usr/games" };
    for (unsigned i = 0; i < ARRAY_SIZE(dirs); i++) {
        snprintf(path, n, "%s/%s", dirs[i], name);
        if (!vfs_stat(path, &st) && st.type == VN_FILE) return true;
    }
    return false;
}

struct start {
    char cmd[VFS_PATH_MAX + 64];
    char label[48];
    int icon;
};

static int start_thread(void *arg)
{
    struct start *st = arg;
    char *argv[16];
    int argc = 0;
    for (char *p = st->cmd; *p && argc < 15;) {
        while (*p == ' ') p++;
        if (!*p) break;
        argv[argc++] = p;
        while (*p && *p != ' ') p++;
        if (*p) *p++ = 0;
    }
    argv[argc] = NULL;
    if (argc) {
        char path[VFS_PATH_MAX];
        struct abi_proc ap;
        if (!find_program(argv[0], path, sizeof(path)) || abi_exec(path, argc, argv, NULL, session_home(), &ap)) {
            char msg[96];
            snprintf(msg, sizeof(msg), "%s could not be started", argv[0]);
            wm_notify(st->label, msg, st->icon);
        }
    }
    kfree(st);
    return 0;
}

/*
 * Start a program with its arguments. The callers are mostly mouse and keyboard handlers of the window
 * manager, which holds its lock meanwhile, while a starting program may well want a window: so the work
 * happens in a thread of its own.
 */
void program_start(const char *cmd, const char *label, int icon)
{
    struct start *st = kzalloc(sizeof(*st));
    if (!st) return;
    strlcpy(st->cmd, cmd, sizeof(st->cmd));
    strlcpy(st->label, label, sizeof(st->label));
    st->icon = icon;
    thread_create_ex("start", start_thread, st, 0, -1, NULL, 64 * 1024);
}

/* "@terminal" starts a built-in app, "!command" runs in a terminal, anything else is a program with arguments */
void launcher_run(const struct launcher *l)
{
    if (!l) return;
    if (l->exec[0] == '@') {
        app_launch(l->exec + 1);
    } else if (l->exec[0] == '!') {
        int terminal_main(void *arg);
        thread_create_ex("Terminal", terminal_main, strdup(l->exec + 1), 0, -1, NULL, 128 * 1024);
    } else {
        program_start(l->exec, l->name, l->icon);
    }
}
