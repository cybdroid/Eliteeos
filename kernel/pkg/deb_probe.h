#pragma once
#include <kernel.h>

#define PROBE_MAX 32

struct probe {
    char missing[PROBE_MAX][64];        /* shared libraries nothing provides */
    int nmissing;
    bool x11, wayland;                  /* draws with X11; can draw with Wayland */
};

/* follow the libraries the programs of these (installed) packages need */
void deb_probe(const char *const *packages, int n, struct probe *out);
/* package names that may ship a library, best first; returns how many */
int deb_packages_for_library(const char *soname, char names[][64], int max);
