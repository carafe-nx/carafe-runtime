#ifndef TEST_FILE_SYSTEM_IOSUPPORT_H
#define TEST_FILE_SYSTEM_IOSUPPORT_H

#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>

struct _reent { int _errno; void *deviceData; };
typedef struct { void *dirStruct; } DIR_ITER;
typedef struct {
    size_t structSize, dirStateSize;
    void *deviceData;
    ssize_t (*read_r)(struct _reent *, void *, char *, size_t);
    off_t (*seek_r)(struct _reent *, void *, off_t, int);
    int (*open_r)(struct _reent *, void *, const char *, int, int);
    int (*close_r)(struct _reent *, void *);
    ssize_t (*write_r)(struct _reent *, void *, const char *, size_t);
    int (*ftruncate_r)(struct _reent *, void *, off_t);
    int (*fsync_r)(struct _reent *, void *);
    int (*fstat_r)(struct _reent *, void *, struct stat *);
    int (*stat_r)(struct _reent *, const char *, struct stat *);
    int (*lstat_r)(struct _reent *, const char *, struct stat *);
    int (*utimes_r)(struct _reent *, const char *, const struct timeval [2]);
    int (*mkdir_r)(struct _reent *, const char *, int);
    int (*rmdir_r)(struct _reent *, const char *);
    int (*unlink_r)(struct _reent *, const char *);
    int (*rename_r)(struct _reent *, const char *, const char *);
    DIR_ITER *(*diropen_r)(struct _reent *, DIR_ITER *, const char *);
    int (*dirnext_r)(struct _reent *, DIR_ITER *, char *, struct stat *);
    int (*dirclose_r)(struct _reent *, DIR_ITER *);
} devoptab_t;

int FindDevice(const char *path);
extern const devoptab_t *devoptab_list[];

#endif
