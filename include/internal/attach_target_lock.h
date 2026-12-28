#ifndef PEAK_ATTACH_TARGET_LOCK_H
#define PEAK_ATTACH_TARGET_LOCK_H

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

/* Keep lock inodes persistent: unlinking a held file permits a second inode
 * to admit another injector for the same target. */
static inline int peak_attach_open_target_lock(pid_t pid, int create)
{
    char directory[128], name[64];
    snprintf(directory, sizeof(directory), "/tmp/peak-attach-locks-%lu",
             (unsigned long)getuid());
    if (create && mkdir(directory, 0700) && errno != EEXIST)
        return -1;
    int dir = open(directory, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    struct stat info;
    if (dir < 0)
        return -1;
    if (fstat(dir, &info) || !S_ISDIR(info.st_mode) ||
        info.st_uid != getuid() || (info.st_mode & 0777) != 0700) {
        close(dir);
        errno = EPERM;
        return -1;
    }
    snprintf(name, sizeof(name), "%ld.lock", (long)pid);
    int flags = O_RDWR | O_NOFOLLOW | O_CLOEXEC;
    if (create)
        flags |= O_CREAT;
    int fd = openat(dir, name, flags, 0600);
    int saved = errno;
    close(dir);
    errno = saved;
    if (fd < 0)
        return -1;
    if (fstat(fd, &info) || !S_ISREG(info.st_mode) || info.st_uid != getuid() ||
        (info.st_mode & 0777) != 0600 || info.st_nlink != 1) {
        close(fd);
        errno = EPERM;
        return -1;
    }
    return fd;
}

#ifdef __linux__
/* Linux flock and POSIX locks are independent. The target owns the record
 * lock for the lifetime of the runtime. A POSIX lock is not inherited at
 * fork, and closing the descriptor at exec releases it. */
static inline struct flock peak_attach_runtime_lock(void)
{
    return (struct flock){.l_type = F_WRLCK, .l_whence = SEEK_SET};
}
#endif

#endif /* PEAK_ATTACH_TARGET_LOCK_H */
