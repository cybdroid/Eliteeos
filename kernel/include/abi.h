/*
 * Starting programs from inside the kernel: native ones and those written for
 * the System V program interface (abi/spawn.c).
 */
#pragma once
#include <kernel.h>

struct tty;
struct process;
struct sv_group;

struct abi_proc { int pid; struct process *legacy; struct sv_group *sv; };

int abi_exec(const char *path, int argc, char **argv, struct tty *tty, const char *cwd, struct abi_proc *out);
int abi_wait(struct abi_proc *p);       /* exit code, -9 killed, below -1000 crashed */
void proc_winch(int pid);
