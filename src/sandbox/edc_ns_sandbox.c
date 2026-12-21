#ifdef __linux__
#define _GNU_SOURCE
#include "edc_ns_sandbox.h"
#include "edc_compat.h"
#include "log.h"
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>
#include <sys/syscall.h>
#include <sys/vfs.h>
#include <unistd.h>

#ifndef PROC_SUPER_MAGIC
#define PROC_SUPER_MAGIC 0x9fa0
#endif
#ifndef SYSFS_MAGIC
#define SYSFS_MAGIC 0x62656572
#endif
#ifndef TMPFS_MAGIC
#define TMPFS_MAGIC 0x01021994
#endif
#ifndef DEVPTS_SUPER_MAGIC
#define DEVPTS_SUPER_MAGIC 0x1cd1
#endif
#ifndef CGROUP_SUPER_MAGIC
#define CGROUP_SUPER_MAGIC 0x27e0eb
#endif
#ifndef CGROUP2_SUPER_MAGIC
#define CGROUP2_SUPER_MAGIC 0x63677270
#endif
#ifndef DEBUGFS_MAGIC
#define DEBUGFS_MAGIC 0x64626720
#endif
#ifndef TRACEFS_MAGIC
#define TRACEFS_MAGIC 0x74726163
#endif
#ifndef SECURITYFS_MAGIC
#define SECURITYFS_MAGIC 0x73636673
#endif
#ifndef BPF_FS_MAGIC
#define BPF_FS_MAGIC 0xcafe4a11
#endif
#ifndef NSFS_MAGIC
#define NSFS_MAGIC 0x6e736673
#endif
#ifndef RAMFS_MAGIC
#define RAMFS_MAGIC 0x858458f6
#endif
#ifndef HUGETLBFS_MAGIC
#define HUGETLBFS_MAGIC 0x958458f6
#endif
#ifndef CONFIGFS_MAGIC
#define CONFIGFS_MAGIC 0x62656570
#endif
#ifndef MQUEUE_MAGIC
#define MQUEUE_MAGIC 0x19800202
#endif
#ifndef SELINUX_MAGIC
#define SELINUX_MAGIC 0xf97cff8c
#endif
#ifndef PSTOREFS_MAGIC
#define PSTOREFS_MAGIC 0x6165676C
#endif
#ifndef PIPEFS_MAGIC
#define PIPEFS_MAGIC 0x50495045
#endif

static int write_id_map(const char *map_file, unsigned int inside_id, unsigned int outside_id)
{
    int fd = open(map_file, O_WRONLY);
    if (fd < 0)
    {
        log_debug("edc_ns_sandbox: cannot open %s: %s", map_file, strerror(errno));
        return -1;
    }

    char buf[64];
    int n = snprintf(buf, sizeof(buf), "%u %u 1\n", inside_id, outside_id);
    if (write(fd, buf, n) != n)
    {
        log_debug("edc_ns_sandbox: cannot write %s: %s", map_file, strerror(errno));
        close(fd);
        return -1;
    }

    close(fd);
    return 0;
}

static bool path_is_mount_point(const char *path)
{
    struct stat st1, st2;
    if (stat(path, &st1) != 0)
        return false;

    char parent[4096];
    if (snprintf(parent, sizeof(parent), "%s", path) >= (int)sizeof(parent))
        return false;
    size_t n = strlen(parent);
    while (n > 1 && parent[n - 1] == '/')
        parent[--n] = '\0';
    char *slash = strrchr(parent, '/');
    if (!slash)
        strcpy(parent, ".");
    else if (slash == parent)
        slash[1] = '\0'; /* keep "/" */
    else
        *slash = '\0';

    int ret = stat(parent, &st2);
    if (ret != 0)
        return false;

    return (st1.st_dev != st2.st_dev) || (st1.st_ino == 2);
}

static bool is_special_fs(const char *path)
{
    if (!path_is_mount_point(path))
        return false;

    struct statfs sfs;
    if (statfs(path, &sfs) != 0)
    {
        log_debug("edc_ns_sandbox: statfs(%s) failed: %s", path, strerror(errno));
        return false;
    }

    switch (sfs.f_type)
    {
    case PROC_SUPER_MAGIC:
    case SYSFS_MAGIC:
    case TMPFS_MAGIC:
    case DEVPTS_SUPER_MAGIC:
    case CGROUP_SUPER_MAGIC:
    case CGROUP2_SUPER_MAGIC:
    case DEBUGFS_MAGIC:
    case TRACEFS_MAGIC:
    case SECURITYFS_MAGIC:
    case BPF_FS_MAGIC:
    case NSFS_MAGIC:
    case RAMFS_MAGIC:
    case HUGETLBFS_MAGIC:
    case CONFIGFS_MAGIC:
    case MQUEUE_MAGIC:
    case SELINUX_MAGIC:
    case PSTOREFS_MAGIC:
    case PIPEFS_MAGIC:
        return true;
    default:
        return false;
    }
}

static bool ns_mount_special_fs(const char *path, int flag)
{
    struct statfs sfs;
    if (statfs(path, &sfs) != 0)
    {
        log_debug("edc_ns_sandbox: statfs(%s) failed: %s", path, strerror(errno));
        return false;
    }

    const char *source = "none";
    const char *fstype = NULL;

    switch (sfs.f_type)
    {
    case PROC_SUPER_MAGIC:
        source = "proc";
        fstype = "proc";
        break;
    case SYSFS_MAGIC:
        source = "sysfs";
        fstype = "sysfs";
        break;
    case TMPFS_MAGIC:
        fstype = "tmpfs";
        break;
    case DEVPTS_SUPER_MAGIC:
        fstype = "devpts";
        break;
    case CGROUP_SUPER_MAGIC:
        fstype = "cgroup";
        break;
    case CGROUP2_SUPER_MAGIC:
        fstype = "cgroup2";
        break;
    case DEBUGFS_MAGIC:
        source = "debugfs";
        fstype = "debugfs";
        break;
    case TRACEFS_MAGIC:
        source = "tracefs";
        fstype = "tracefs";
        break;
    case SECURITYFS_MAGIC:
        source = "securityfs";
        fstype = "securityfs";
        break;
    case BPF_FS_MAGIC:
        source = "bpf";
        fstype = "bpf";
        break;
    case RAMFS_MAGIC:
        fstype = "ramfs";
        break;
    case HUGETLBFS_MAGIC:
        fstype = "hugetlbfs";
        break;
    case CONFIGFS_MAGIC:
        source = "configfs";
        fstype = "configfs";
        break;
    case MQUEUE_MAGIC:
        source = "mqueue";
        fstype = "mqueue";
        break;
    case PSTOREFS_MAGIC:
        fstype = "pstore";
        break;
    default:
        log_debug("edc_ns_sandbox: no mount type for fs 0x%" PRIx64 " at %s", (uint64_t)sfs.f_type, path);
        return false;
    }

    if ((sfs.f_type == PROC_SUPER_MAGIC || sfs.f_type == SYSFS_MAGIC || sfs.f_type == CGROUP_SUPER_MAGIC ||
         sfs.f_type == CGROUP2_SUPER_MAGIC || sfs.f_type == DEBUGFS_MAGIC || sfs.f_type == TRACEFS_MAGIC ||
         sfs.f_type == SECURITYFS_MAGIC || sfs.f_type == BPF_FS_MAGIC))
    {
        log_debug("edc_ns_sandbox: skip remount of restricted fs at %s in user namespace", path);
        return false;
    }

    if (umount2(path, MNT_DETACH) != 0 && errno != EINVAL)
    {
        log_debug("edc_ns_sandbox: umount2(%s) failed: %s", path, strerror(errno));
        return false;
    }

    if (mount(source, path, fstype, flag, NULL) != 0)
    {
        log_debug("edc_ns_sandbox: mount(%s, %s) at %s failed: %s", source, fstype, path, strerror(errno));
        return false;
    }

    return true;
}

static bool ns_mount_dir_as_rw(const char *path)
{
    if (mount(path, path, NULL, MS_BIND, NULL) != 0)
    {
        log_debug("edc_ns_sandbox: MS_BIND on %s failed: %s", path, strerror(errno));
        return false;
    }

    if (mount(NULL, path, NULL, MS_REMOUNT | MS_BIND, NULL) != 0)
    {
        struct statvfs vfs;
        if (statvfs(path, &vfs) == 0 && (vfs.f_flag & ST_RDONLY))
        {
            log_debug("edc_ns_sandbox: MS_REMOUNT | MS_BIND on %s failed: %s", path, strerror(errno));
            return false;
        }
        log_debug("edc_ns_sandbox: remount of %s not needed (bind already rw)", path);
    }

    return true;
}

static bool ns_mount_dir_as_ro(const char *path)
{
    if (mount(NULL, path, NULL, MS_REMOUNT | MS_BIND | MS_RDONLY, NULL) != 0)
    {
        if (mount(path, path, NULL, MS_BIND, NULL) != 0 ||
            mount(NULL, path, NULL, MS_REMOUNT | MS_BIND | MS_RDONLY, NULL) != 0)
        {
            log_debug("edc_ns_sandbox: cannot remount %s read-only: %s", path, strerror(errno));
        }
    }

    struct statvfs vfs;
    if (statvfs(path, &vfs) == 0 && (vfs.f_flag & ST_RDONLY))
        return true;

    log_debug("edc_ns_sandbox: %s kept writable (read-only remount not permitted)", path);
    return false;
}

static bool ns_mask_file(const char *path, const char *scratch_base)
{
    const char *bases[2] = {scratch_base, "/tmp"};
    char tmpl[PATH_MAX];
    char *dir = NULL;
    for (size_t b = 0; b < sizeof(bases) / sizeof(bases[0]) && !dir; b++)
    {
        if (!bases[b] || !bases[b][0])
            continue;
        if (b > 0 && scratch_base && strcmp(bases[b - 1], bases[b]) == 0)
            continue;
        if (snprintf(tmpl, sizeof(tmpl), "%s/.edc-mask-XXXXXX", bases[b]) >= (int)sizeof(tmpl))
            continue;
        dir = mkdtemp(tmpl);
    }
    if (!dir)
        return false;

    bool ok = false;
    char node[PATH_MAX];
    if (mount("tmpfs", dir, "tmpfs", MS_NOSUID | MS_NODEV, "size=64k,mode=700") != 0)
    {
        log_debug("edc_ns_sandbox: mask tmpfs on %s failed: %s", dir, strerror(errno));
    }
    else if (snprintf(node, sizeof(node), "%s/m", dir) >= (int)sizeof(node))
    {
        log_debug("edc_ns_sandbox: scratch path too long: %s", dir);
    }
    else if (mknod(node, S_IFCHR | 0600, makedev(0, 0)) != 0)
    {
        log_debug("edc_ns_sandbox: mknod(0:0) in %s failed: %s", dir, strerror(errno));
    }
    else
    {
        int probe = open(node, O_RDONLY | O_CLOEXEC);
        if (probe >= 0)
        {
            close(probe);
            log_debug("edc_ns_sandbox: a 0:0 node is openable here, cannot use it as a mask");
        }
        else if (mount(node, path, NULL, MS_BIND, NULL) != 0)
        {
            log_debug("edc_ns_sandbox: bind mask node over %s failed: %s", path, strerror(errno));
        }
        else
        {
            ok = true;
        }
    }

    umount2(dir, MNT_DETACH);
    rmdir(dir);
    return ok;
}

static bool ns_mask_path(const char *path, const char *scratch_base)
{
    struct stat st;
    if (stat(path, &st) != 0)
        return false;

    if (S_ISDIR(st.st_mode))
    {
        if (mount("tmpfs", path, "tmpfs", MS_RDONLY | MS_NOSUID | MS_NODEV, "size=1k,mode=000") != 0)
        {
            log_debug("edc_ns_sandbox: mask tmpfs on %s failed: %s", path, strerror(errno));
            return false;
        }
        log_info("edc_ns_sandbox: masked %s", path);
        return true;
    }

    if (ns_mask_file(path, scratch_base))
    {
        log_info("edc_ns_sandbox: masked %s (unopenable)", path);
        return true;
    }

    char tmpl[] = "/tmp/.edc-mask-XXXXXX";
    int fd = mkstemp(tmpl);
    if (fd < 0)
    {
        log_debug("edc_ns_sandbox: cannot create mask file: %s", strerror(errno));
        return false;
    }
    close(fd);
    if (mount(tmpl, path, NULL, MS_BIND, NULL) != 0)
    {
        log_debug("edc_ns_sandbox: mask empty file on %s failed: %s", path, strerror(errno));
        unlink(tmpl);
        return false;
    }
    unlink(tmpl);

    log_warn("edc_ns_sandbox: masked %s with an EMPTY FILE (open still succeeds, contents are gone)", path);
    return true;
}

bool edc_ns_sandbox_apply(const char **ro_paths, const char **rw_paths, const char **deny_paths, bool *enforced)
{
    if (enforced)
        *enforced = false;
    if (!rw_paths || !rw_paths[0])
    {
        log_error("edc_ns_sandbox: requires at least one rw_path");
        return false;
    }

    uid_t uid = getuid();
    gid_t gid = getgid();

    bool have_userns = false;
    if (syscall(SYS_unshare, CLONE_NEWUSER) == 0)
    {
        have_userns = true;

        int fd = open("/proc/self/setgroups", O_WRONLY);
        if (fd >= 0)
        {
            int ret = write(fd, "deny\n", 5);
            (void)ret;
            close(fd);
        }

        if (write_id_map("/proc/self/uid_map", 0, uid) != 0 || write_id_map("/proc/self/gid_map", 0, gid) != 0)
        {
            log_warn("edc_ns_sandbox: uid_map/gid_map write failed");
        }
    }

    log_info("edc_ns_sandbox: uid = %d, gid = %d --> uid = %d, gid = %d", (int)uid, (int)gid, (int)getuid(),
             (int)getgid());

    if (!have_userns)
    {
        log_debug("edc_ns_sandbox: need root privileges for mount namespace");
        return true;
    }

    if (syscall(SYS_unshare, CLONE_NEWNS) != 0)
    {
        log_debug("edc_ns_sandbox: CLONE_NEWNS failed: %s", strerror(errno));
        return true;
    }

    if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0)
    {
        log_debug("edc_ns_sandbox: MS_PRIVATE on / failed: %s", strerror(errno));
        return false;
    }

    if (mount(NULL, "/", NULL, MS_REMOUNT | MS_BIND | MS_RDONLY, NULL))
    {
        log_debug("edc_ns_sandbox: MS_REMOUNT | MS_BIND | MS_RDONLY on / failed: %s", strerror(errno));
        return false;
    }

    for (int i = 0; ro_paths[i]; ++i)
    {
        if (!is_special_fs(ro_paths[i]))
            continue;

        if (!ns_mount_dir_as_ro(ro_paths[i]))
        {
            log_debug("edc_ns_sandbox: %s left read-only not enforced", ro_paths[i]);
            continue;
        }

        log_info("edc_ns_sandbox: mount %s as readonly.", ro_paths[i]);
    }

    for (int i = 0; rw_paths[i]; i++)
    {
        struct statvfs pre;
        if (statvfs(rw_paths[i], &pre) == 0 && !(pre.f_flag & ST_RDONLY))
            continue;

        if (ns_mount_dir_as_rw(rw_paths[i]))
            continue;
        if (is_special_fs(rw_paths[i]) && ns_mount_special_fs(rw_paths[i], 0))
            continue;
        log_debug("edc_ns_sandbox: could not make %s writable", rw_paths[i]);
    }

    if (deny_paths)
    {
        for (int i = 0; deny_paths[i]; i++)
        {
            if (!ns_mask_path(deny_paths[i], rw_paths[0]))
                log_warn("edc_ns_sandbox: deny path %s was NOT masked -- it stays reachable", deny_paths[i]);
        }
    }

    bool root_ro = false;
    struct statvfs vfs;
    if (statvfs("/", &vfs) == 0)
        root_ro = (vfs.f_flag & ST_RDONLY) != 0;

    bool rw_ok = true;
    for (int i = 0; rw_paths[i]; i++)
    {
        struct statvfs rv;
        if (statvfs(rw_paths[i], &rv) == 0 && (rv.f_flag & ST_RDONLY))
        {
            log_debug("edc_ns_sandbox: rw path %s is still read-only", rw_paths[i]);
            rw_ok = false;
            break;
        }
    }

    if (enforced)
        *enforced = root_ro && rw_ok;

    log_info("edc_ns_sandbox: namespace sandbox applied (userns=%s, root_ro=%d, rw_ok=%d)", have_userns ? "yes" : "no",
             root_ro, rw_ok);
    return true;
}

#else /* !__linux__ */
#include "edc_ns_sandbox.h"
bool edc_ns_sandbox_apply(const char **ro_paths, const char **rw_paths, const char **deny_paths, bool *enforced)
{
    (void)ro_paths;
    (void)rw_paths;
    (void)deny_paths;
    if (enforced)
        *enforced = false;
    return false;
}

#endif
