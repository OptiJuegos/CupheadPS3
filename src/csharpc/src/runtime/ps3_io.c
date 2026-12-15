// PS3 newlib filesystem ABI: use SDK types and errno macros, never Linux struct offsets.
#if defined(CSHARPC_TARGET_PS3)
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <dirent.h>
#include "csrt_pthread.h"

_Static_assert(sizeof(off_t) == 8, "PS3 IO requires 64-bit off_t");
_Static_assert(sizeof(ssize_t) == 8, "PS3 IO requires 64-bit ssize_t");
_Static_assert(sizeof(void*) == 8, "PS3 IO requires LP64");
_Static_assert(O_CREAT == 0x200 && O_TRUNC == 0x400 && O_EXCL == 0x800 &&
               O_SYNC == 0x2000 && O_NONBLOCK == 0x4000 && O_NOCTTY == 0x8000 &&
               O_CLOEXEC == 0x40000 && O_NOFOLLOW == 0x100000 && O_DIRECTORY == 0x200000,
               "PS3 newlib open flags changed");
_Static_assert(ENOENT == (int32_t)0x80010006u && ERANGE == (int32_t)0x8001001cu &&
               EINTR == (int32_t)0x8001001fu, "PS3 LV2 errno changed");
_Static_assert(S_IFMT == 0xf000 && S_IFREG == 0x8000 && S_IFDIR == 0x4000 &&
               S_IRUSR == 0400 && S_IWUSR == 0200 && S_IWGRP == 0020 && S_IWOTH == 0002,
               "SDK mode bits must match the .NET PAL");

int csrt_ps3_io_to_pal(int error)
{
    if (error == 0) return 0;
#define PS3_ERRNO(name, pal) if (error == name) return 0x10000 + pal;
#include "ps3_io_errno.h"
#undef PS3_ERRNO
    return 0x1ffff;
}

int csrt_ps3_io_from_pal(int error)
{
    if (error == 0) return 0;
#define PS3_ERRNO(name, pal) if (error == 0x10000 + pal) return name;
#include "ps3_io_errno.h"
#undef PS3_ERRNO
    return -1;
}

char* csrt_ps3_io_getcwd(char* buffer, size_t size) { return getcwd(buffer, size); }
int csrt_ps3_io_chdir(const char* path) { return chdir(path); }
int csrt_ps3_io_setenv(const char* name, const char* value, int overwrite) { return setenv(name, value, overwrite); }
int csrt_ps3_io_unsetenv(const char* name) { return unsetenv(name); }
int csrt_ps3_io_mkdir(const char* path, int mode) { return mkdir(path, (mode_t)mode); }
int csrt_ps3_io_rmdir(const char* path) { return rmdir(path); }
int csrt_ps3_io_unlink(const char* path) { return unlink(path); }
/* cellFsRename refuses an existing target; POSIX rename (File.Move with overwrite) replaces a file. */
int csrt_ps3_io_rename(const char* from, const char* to)
{
    if (rename(from, to) == 0) return 0;
    int error = errno;
    struct stat source, target;
    if (error != EEXIST || stat(from, &source) != 0 || stat(to, &target) != 0 ||
        !S_ISREG(source.st_mode) || !S_ISREG(target.st_mode) || unlink(to) != 0)
    {
        errno = error;
        return -1;
    }
    return rename(from, to);
}
int csrt_ps3_io_ftruncate(int fd, int64_t size) { return ftruncate(fd, (off_t)size); }
int csrt_ps3_io_fsync(int fd) { return fsync(fd); }
char* csrt_ps3_io_strerror_r(int error, char* buffer, size_t size)
{
    return strerror_r(error, buffer, size);
}

// Serialize managed position-dependent operations. External code using the same descriptor
// must provide its own synchronization; the SDK does not export atomic pread/pwrite.
static pthread_mutex_t io_position_lock = PTHREAD_MUTEX_INITIALIZER;
static int lock_io(void)
{
    int error = pthread_mutex_lock(&io_position_lock);
    if (error != 0) { errno = error; return -1; }
    return 0;
}
static void unlock_io(void)
{
    int saved = errno;
    pthread_mutex_unlock(&io_position_lock);
    errno = saved;
}
ssize_t csrt_ps3_io_read(int fd, void* buffer, size_t count)
{
    if (lock_io() != 0) return -1;
    ssize_t n = read(fd, buffer, count);
    unlock_io();
    return n;
}
ssize_t csrt_ps3_io_write(int fd, const void* buffer, size_t count)
{
    if (lock_io() != 0) return -1;
    ssize_t n = write(fd, buffer, count);
    unlock_io();
    return n;
}
int64_t csrt_ps3_io_lseek(int fd, int64_t offset, int whence)
{
    if (lock_io() != 0) return -1;
    off_t result = lseek(fd, (off_t)offset, whence);
    unlock_io();
    return result;
}
static ssize_t positioned(int fd, void* buffer, size_t count, int64_t offset, int writing)
{
    if (offset < 0) { errno = EINVAL; return -1; }
    if (lock_io() != 0) return -1;
    off_t original = lseek(fd, 0, SEEK_CUR);
    if (original == (off_t)-1) { unlock_io(); return -1; }
    ssize_t n = -1;
    if (lseek(fd, (off_t)offset, SEEK_SET) != (off_t)-1)
        n = writing ? write(fd, buffer, count) : read(fd, buffer, count);
    int saved = errno;
    off_t restored;
    do { restored = lseek(fd, original, SEEK_SET); } while (restored == (off_t)-1 && errno == EINTR);
    if (restored == (off_t)-1) n = -1;
    else errno = saved;
    unlock_io();
    return n;
}
ssize_t csrt_ps3_io_pread(int fd, void* buffer, size_t count, int64_t offset)
{
    return positioned(fd, buffer, count, offset, 0);
}
ssize_t csrt_ps3_io_pwrite(int fd, void* buffer, size_t count, int64_t offset)
{
    return positioned(fd, buffer, count, offset, 1);
}

// .NET PAL FileStatus, fixed-width fields independent of SDK struct stat.
typedef struct {
    int32_t flags, mode;
    uint32_t uid, gid;
    int64_t size, atime, atime_nsec, mtime, mtime_nsec, ctime, ctime_nsec;
    int64_t birthtime, birthtime_nsec, dev, rdev, ino;
    uint32_t user_flags;
    int32_t hard_link_count;
} pal_file_status;
_Static_assert(sizeof(pal_file_status) == 120 && offsetof(pal_file_status, hard_link_count) == 116 &&
               offsetof(pal_file_status, size) == 16, "PAL FileStatus layout changed");

static void convert_stat(const struct stat* s, void* output)
{
    pal_file_status p = {0};
    p.mode = s->st_mode; p.uid = s->st_uid; p.gid = s->st_gid;
    p.size = s->st_size;
    p.atime = s->st_atim.tv_sec; p.atime_nsec = s->st_atim.tv_nsec;
    p.mtime = s->st_mtim.tv_sec; p.mtime_nsec = s->st_mtim.tv_nsec;
    p.ctime = s->st_ctim.tv_sec; p.ctime_nsec = s->st_ctim.tv_nsec;
    p.dev = s->st_dev; p.rdev = s->st_rdev; p.ino = s->st_ino;
    p.hard_link_count = s->st_nlink;
    memcpy(output, &p, sizeof p);
}
int csrt_ps3_io_stat(const char* path, void* output)
{
    struct stat s = {0};
    int r;
    do { r = stat(path, &s); } while (r < 0 && errno == EINTR);
    if (r == 0) convert_stat(&s, output);
    return r;
}
int csrt_ps3_io_fstat(int fd, void* output)
{
    struct stat s = {0};
    int r;
    do { r = fstat(fd, &s); } while (r < 0 && errno == EINTR);
    if (r == 0) convert_stat(&s, output);
    return r;
}

typedef struct {
    const char* name;
    int32_t name_length;
    int32_t inode_type;
} pal_directory_entry;
_Static_assert(sizeof(pal_directory_entry) == 16, "PAL DirectoryEntry layout changed");
DIR* csrt_ps3_io_opendir(const char* path) { return opendir(path); }
int csrt_ps3_io_closedir(DIR* dir) { return closedir(dir); }
int csrt_ps3_io_readdir(DIR* dir, void* output)
{
    pal_directory_entry entry = {0};
    errno = 0;
    struct dirent* d = readdir(dir);
    if (!d) {
        int error = errno;
        memcpy(output, &entry, sizeof entry);
        return error == 0 ? -1 : error;
    }
    entry.name = d->d_name;
    entry.name_length = -1;
    switch (d->d_type) {
        case DT_DIR: entry.inode_type = 4; break;
        case DT_REG: entry.inode_type = 8; break;
        case DT_LNK: entry.inode_type = 10; break;
        default: break;
    }
    memcpy(output, &entry, sizeof entry);
    return 0;
}
#endif
