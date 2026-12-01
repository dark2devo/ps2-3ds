/*
 * rt_fs.h -- the host file system as ps2rt's memory cards see it.
 *
 * Small wrappers so the card code (memcard.c) never calls the host API
 * directly. rt_fs.c implements them with stdio, <dirent.h> and <sys/stat.h>,
 * which both the PC (glibc, mingw) and the 3DS (devkitARM newlib with
 * "sdmc:/..." paths) provide; a platform without them replaces rt_fs.c.
 */
#ifndef PS2RT_FS_H
#define PS2RT_FS_H

#include <stdint.h>

typedef struct rt_file rt_file;
typedef struct rt_dir rt_dir;

typedef struct rt_fs_stat {
    int      is_dir;
    uint32_t size;          /* bytes (files) */
    int64_t  mtime;         /* seconds since 1970-01-01 UTC */
} rt_fs_stat;

/* mode: "rb" (read), "r+b" (read/write, must exist), "w+b" (create) */
rt_file *rt_fs_open(const char *path, const char *mode);
void     rt_fs_close(rt_file *f);
int32_t  rt_fs_read(rt_file *f, void *buf, uint32_t len);
int32_t  rt_fs_write(rt_file *f, const void *buf, uint32_t len);
int      rt_fs_seek(rt_file *f, uint32_t pos);
int      rt_fs_flush(rt_file *f);

/* 0 and *st filled, or -1 if the path does not exist */
int      rt_fs_stat_path(const char *path, rt_fs_stat *st);
int      rt_fs_mkdir(const char *path);         /* one level */
int      rt_fs_mkdirs(const char *path);        /* with the parents */
int      rt_fs_remove(const char *path);        /* a file */
int      rt_fs_rmdir(const char *path);         /* an empty directory */
int      rt_fs_rename(const char *from, const char *to);

/* entry names without "." and ".."; NULL at the end */
rt_dir     *rt_fs_opendir(const char *path);
const char *rt_fs_readdir(rt_dir *d);
void        rt_fs_closedir(rt_dir *d);

#endif
