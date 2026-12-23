/*
 * Path mapping for the compatibility root (see compat.h).
 */
#include <kernel.h>
#include <compat.h>
#include <vfs.h>

static const char *private_paths[] = {
    "/proc", "/sys", "/dev", "/tmp", "/run", "/var/run", "/var/tmp", "/home", "/root", "/mnt", "/disk", "/media",
    "/etc/zenith", "/etc/passwd", "/etc/group", "/etc/shadow", "/etc/hosts", "/etc/resolv.conf", "/etc/hostname",
    "/etc/localtime", "/etc/timezone", "/etc/nsswitch.conf", "/etc/machine-id", "/etc/os-release", COMPAT_ROOT,
};

bool compat_is_private(const char *path)
{
    if (!path[0] || (path[0] == '/' && !path[1])) return true;
    for (unsigned i = 0; i < ARRAY_SIZE(private_paths); i++) {
        size_t n = strlen(private_paths[i]);
        if (!strncmp(path, private_paths[i], n) && (!path[n] || path[n] == '/')) return true;
    }
    return false;
}

static bool is_folder(const char *path)
{
    vnode_t *vn = vfs_lookup(path);
    return vn && vn->type == VN_DIR;
}

const char *compat_map(const char *path, char *buf, size_t n)
{
    if (path[0] != '/' || compat_is_private(path) || !vfs_lookup(COMPAT_ROOT)) return path;
    if ((size_t)snprintf(buf, n, COMPAT_ROOT "%s", path) >= n) return path;
    if (vfs_lookup_nofollow(buf)) return buf;
    if (vfs_lookup_nofollow(path)) return path;
    /* a new file goes where its folder is */
    char dir[VFS_PATH_MAX], mapped[VFS_PATH_MAX];
    strlcpy(dir, path, sizeof(dir));
    char *slash = strrchr(dir, '/');
    if (!slash || slash == dir) return path;
    *slash = 0;
    snprintf(mapped, sizeof(mapped), COMPAT_ROOT "%s", dir);
    return is_folder(mapped) && !is_folder(dir) ? buf : path;
}

int compat_prepare(void)
{
    static const char *dirs[] = { "/opt", COMPAT_ROOT, COMPAT_ROOT "/usr", COMPAT_ROOT "/usr/bin", COMPAT_ROOT "/usr/sbin",
                                  COMPAT_ROOT "/usr/lib", COMPAT_ROOT "/usr/lib64", COMPAT_ROOT "/etc", COMPAT_ROOT "/var" };
    for (unsigned i = 0; i < ARRAY_SIZE(dirs); i++)
        if (!vfs_lookup(dirs[i]) && vfs_mkdir(dirs[i])) return -1;
    static const char *links[][2] = {
        { "usr/bin", COMPAT_ROOT "/bin" }, { "usr/sbin", COMPAT_ROOT "/sbin" },
        { "usr/lib", COMPAT_ROOT "/lib" }, { "usr/lib64", COMPAT_ROOT "/lib64" },
    };
    for (unsigned i = 0; i < ARRAY_SIZE(links); i++)
        if (!vfs_lookup_nofollow(links[i][1]) && vfs_symlink(links[i][0], links[i][1])) return -1;
    return 0;
}
