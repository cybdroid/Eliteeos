/*
 * The compatibility root: programs made for other systems are installed below
 * it and see it as if it were the top of the file system, except for the parts
 * that belong to the running system (devices, processes, the user's files).
 */
#pragma once
#include <kernel.h>

#define COMPAT_ROOT "/opt/compat"

/* a path that always means the system's own file, whatever is installed */
bool compat_is_private(const char *path);

/* the file a System V program means by an absolute path: the one below the compatibility root when it is there
 * (or has to be created there), otherwise the path itself. buf is used for the answer when it differs. */
const char *compat_map(const char *path, char *buf, size_t n);

/* create the root's skeleton: the folders and the /bin, /lib ... links that packages rely on */
int compat_prepare(void);
