// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * u60-unshare.c - Self-contained static namespace launcher for U60 Pro (MU5250)
 *
 * Replaces external util-linux/busybox `unshare` with zero shared-library or
 * OpenWrt package-selection dependencies, supporting Stock B31 and Custom
 * OpenWrt 25.12 environments identically.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef CLONE_NEWCGROUP
#define CLONE_NEWCGROUP 0x02000000
#endif

static int write_proc_file(const char *path, const char * content, int ignore_enoent)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        if (ignore_enoent && errno == ENOENT)
            return 0;
        fprintf(stderr, "unshare: open %s: %s\n", path, strerror(errno));
        return -1;
    }
    size_t len = strlen(content);
    ssize_t wr = write(fd, content, len);
    int saved = errno;
    close(fd);
    if (wr != (ssize_t)len) {
        fprintf(stderr, "unshare: write %s: %s\n", path, strerror(saved));
        return -1;
    }
    return 0;
}

static int parse_propagation(const char *arg, unsigned long *out_flags)
{
    if (strcmp(arg, "private") == 0) {
        *out_flags = MS_REC | MS_PRIVATE;
    } else if (strcmp(arg, "slave") == 0) {
        *out_flags = MS_REC | MS_SLAVE;
    } else if (strcmp(arg, "shared") == 0) {
        *out_flags = MS_REC | MS_SHARED;
    } else if (strcmp(arg, "unchanged") == 0) {
        *out_flags = 0;
    } else {
        fprintf(stderr, "unshare: unsupported propagation mode: %s\n", arg);
        return -1;
    }
    return 0;
}

static void usage(FILE *out, const char *prog)
{
    fprintf(out,
            "Usage: %s [options] [--] [<program> [<argument>...]]\n"
            "Options:\n"
            "  -m, --mount               unshare mounts namespace\n"
            "  -u, --uts                 unshare UTS namespace\n"
            "  -i, --ipc                 unshare System V IPC namespace\n"
            "  -n, --net                 unshare network namespace\n"
            "  -p, --pid                 unshare pid namespace\n"
            "  -U, --user                unshare user namespace\n"
            "  -C, --cgroup              unshare cgroup namespace\n"
            "  -f, --fork                fork before launching <program>\n"
            "  -r, --map-root-user       map current euid/egid to root in user namespace\n"
            "      --mount-proc[=<dir>]  mount proc filesystem first (implies --mount)\n"
            "      --propagation <mode>  modify mount propagation (private|slave|shared|unchanged)\n"
            "  -V, --version             output version information and exit\n"
            "  -h, --help                display this help and exit\n",
            prog);
}

int main(int argc, char **argv)
{
    int unshare_flags = 0;
    int do_fork = 0;
    int map_root = 0;
    int prop_set = 0;
    unsigned long prop_flags = MS_REC | MS_PRIVATE;
    const char *mount_proc_dir = NULL;

    int i = 1;
    while (i < argc) {
        const char *a = argv[i];
        if (strcmp(a, "--") == 0) {
            i++;
            break;
        }
        if (a[0] != '-' || a[1] == '\0') {
            break;
        }
        if (a[1] == '-') {
            if (strcmp(a, "--mount") == 0) {
                unshare_flags |= CLONE_NEWNS;
            } else if (strncmp(a, "--mount=", 8) == 0) {
                unshare_flags |= CLONE_NEWNS;
            } else if (strcmp(a, "--uts") == 0) {
                unshare_flags |= CLONE_NEWUTS;
            } else if (strcmp(a, "--ipc") == 0) {
                unshare_flags |= CLONE_NEWIPC;
            } else if (strcmp(a, "--net") == 0) {
                unshare_flags |= CLONE_NEWNET;
            } else if (strcmp(a, "--pid") == 0) {
                unshare_flags |= CLONE_NEWPID;
            } else if (strcmp(a, "--user") == 0) {
                unshare_flags |= CLONE_NEWUSER;
            } else if (strcmp(a, "--cgroup") == 0) {
                unshare_flags |= CLONE_NEWCGROUP;
            } else if (strcmp(a, "--fork") == 0) {
                do_fork = 1;
            } else if (strcmp(a, "--map-root-user") == 0) {
                unshare_flags |= CLONE_NEWUSER;
                map_root = 1;
            } else if (strcmp(a, "--mount-proc") == 0) {
                unshare_flags |= CLONE_NEWNS;
                mount_proc_dir = "/proc";
            } else if (strncmp(a, "--mount-proc=", 13) == 0) {
                unshare_flags |= CLONE_NEWNS;
                mount_proc_dir = a + 13;
            } else if (strcmp(a, "--propagation") == 0) {
                if (i + 1 >= argc) {
                    fprintf(stderr, "unshare: option '--propagation' requires an argument\n");
                    return 1;
                }
                if (parse_propagation(argv[++i], &prop_flags) != 0)
                    return 1;
                prop_set = 1;
            } else if (strncmp(a, "--propagation=", 14) == 0) {
                if (parse_propagation(a + 14, &prop_flags) != 0)
                    return 1;
                prop_set = 1;
            } else if (strcmp(a, "--version") == 0) {
                puts("unshare (u60-static) 1.0");
                return 0;
            } else if (strcmp(a, "--help") == 0) {
                usage(stdout, argv[0]);
                return 0;
            } else {
                fprintf(stderr, "unshare: unrecognized option '%s'\n", a);
                return 1;
            }
            i++;
            continue;
        }

        /* Short options (may be bundled, e.g. -mnf) */
        for (size_t j = 1; a[j] != '\0'; j++) {
            switch (a[j]) {
            case 'm': unshare_flags |= CLONE_NEWNS; break;
            case 'u': unshare_flags |= CLONE_NEWUTS; break;
            case 'i': unshare_flags |= CLONE_NEWIPC; break;
            case 'n': unshare_flags |= CLONE_NEWNET; break;
            case 'p': unshare_flags |= CLONE_NEWPID; break;
            case 'U': unshare_flags |= CLONE_NEWUSER; break;
            case 'C': unshare_flags |= CLONE_NEWCGROUP; break;
            case 'f': do_fork = 1; break;
            case 'r':
                unshare_flags |= CLONE_NEWUSER;
                map_root = 1;
                break;
            case 'V':
                puts("unshare (u60-static) 1.0");
                return 0;
            case 'h':
                usage(stdout, argv[0]);
                return 0;
            default:
                fprintf(stderr, "unshare: invalid option -- '%c'\n", a[j]);
                return 1;
            }
        }
        i++;
    }

    (void)prop_set;
    uid_t orig_uid = geteuid();
    gid_t orig_gid = getegid();

    if (unshare_flags != 0 && unshare(unshare_flags) != 0) {
        fprintf(stderr, "unshare: unshare(0x%x) failed: %s\n", unshare_flags, strerror(errno));
        return 1;
    }

    if (map_root) {
        char buf[64];
        if (write_proc_file("/proc/self/setgroups", "deny", 1) != 0)
            return 1;
        snprintf(buf, sizeof(buf), "0 %u 1\n", (unsigned)orig_uid);
        if (write_proc_file("/proc/self/uid_map", buf, 0) != 0)
            return 1;
        snprintf(buf, sizeof(buf), "0 %u 1\n", (unsigned)orig_gid);
        if (write_proc_file("/proc/self/gid_map", buf, 0) != 0)
            return 1;
    }

    if (do_fork) {
        pid_t pid = fork();
        if (pid < 0) {
            fprintf(stderr, "unshare: fork failed: %s\n", strerror(errno));
            return 1;
        }
        if (pid > 0) {
            int st = 0;
            while (waitpid(pid, &st, 0) < 0) {
                if (errno != EINTR) {
                    fprintf(stderr, "unshare: waitpid failed: %s\n", strerror(errno));
                    return 1;
                }
            }
            if (WIFEXITED(st))
                return WEXITSTATUS(st);
            if (WIFSIGNALED(st))
                return 128 + WTERMSIG(st);
            return 1;
        }
    }

    if ((unshare_flags & CLONE_NEWNS) && prop_flags != 0) {
        if (mount("none", "/", NULL, prop_flags, NULL) != 0) {
            fprintf(stderr, "unshare: cannot change root filesystem propagation: %s\n", strerror(errno));
            return 1;
        }
    }

    if (mount_proc_dir != NULL) {
        mount("none", mount_proc_dir, NULL, MS_PRIVATE | MS_REC, NULL);
        if (mount("proc", mount_proc_dir, "proc", MS_NOSUID | MS_NOEXEC | MS_NODEV, NULL) != 0) {
            fprintf(stderr, "unshare: mount %s failed: %s\n", mount_proc_dir, strerror(errno));
            return 1;
        }
    }

    if (i < argc) {
        execvp(argv[i], &argv[i]);
        int err = errno;
        fprintf(stderr, "unshare: failed to execute %s: %s\n", argv[i], strerror(err));
        return (err == ENOENT) ? 127 : 126;
    }

    const char *sh = getenv("SHELL");
    if (!sh || !sh[0])
        sh = "/bin/sh";
    char *const sh_argv[] = { (char *)sh, NULL };
    execvp(sh, sh_argv);
    int err = errno;
    fprintf(stderr, "unshare: failed to execute %s: %s\n", sh, strerror(err));
    return (err == ENOENT) ? 127 : 126;
}
