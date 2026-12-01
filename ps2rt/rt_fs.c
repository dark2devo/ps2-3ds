/*
 * rt_fs.c -- rt_fs.h on stdio/dirent/stat (glibc, mingw, devkitARM newlib).
 */
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include "rt_fs.h"

#ifdef _WIN32
#include <direct.h>
#define MKDIR(p) _mkdir(p)
#else
#define MKDIR(p) mkdir(p, 0777)
#endif

struct rt_dir { DIR *d; };

rt_file *rt_fs_open(const char *path, const char *mode)
{
    return (rt_file *)fopen(path, mode);
}

void rt_fs_close(rt_file *f)
{
    if (f)
        fclose((FILE *)f);
}

int32_t rt_fs_read(rt_file *f, void *buf, uint32_t len)
{
    return (int32_t)fread(buf, 1, len, (FILE *)f);
}

int32_t rt_fs_write(rt_file *f, const void *buf, uint32_t len)
{
    return (int32_t)fwrite(buf, 1, len, (FILE *)f);
}

int rt_fs_seek(rt_file *f, uint32_t pos)
{
    return fseek((FILE *)f, (long)pos, SEEK_SET) ? -1 : 0;
}

int rt_fs_flush(rt_file *f)
{
    return fflush((FILE *)f) ? -1 : 0;
}

int rt_fs_stat_path(const char *path, rt_fs_stat *st)
{
    struct stat s;
    if (stat(path, &s) != 0)
        return -1;
    st->is_dir = S_ISDIR(s.st_mode) ? 1 : 0;
    st->size = st->is_dir ? 0 : (uint32_t)s.st_size;
    st->mtime = (int64_t)s.st_mtime;
    return 0;
}

int rt_fs_mkdir(const char *path)
{
    return MKDIR(path) == 0 ? 0 : -1;
}

int rt_fs_mkdirs(const char *path)
{
    char tmp[1024];
    size_t n = strlen(path);
    if (n == 0 || n >= sizeof tmp)
        return -1;
    memcpy(tmp, path, n + 1);
    for (size_t i = 1; i <= n; i++) {
        if (tmp[i] != '/' && tmp[i] != 0)
            continue;
        char c = tmp[i];
        tmp[i] = 0;
        /* skip "sdmc:" style device prefixes */
        if (tmp[i - 1] != ':' && MKDIR(tmp) != 0 && errno != EEXIST)
            return -1;
        tmp[i] = c;
    }
    rt_fs_stat st;
    return rt_fs_stat_path(path, &st) == 0 && st.is_dir ? 0 : -1;
}

int rt_fs_remove(const char *path)
{
    return remove(path) == 0 ? 0 : -1;
}

int rt_fs_rmdir(const char *path)
{
    return rmdir(path) == 0 ? 0 : -1;
}

int rt_fs_rename(const char *from, const char *to)
{
    return rename(from, to) == 0 ? 0 : -1;
}

rt_dir *rt_fs_opendir(const char *path)
{
    static struct rt_dir pool[4];
    for (int i = 0; i < 4; i++) {
        if (pool[i].d)
            continue;
        pool[i].d = opendir(path);
        return pool[i].d ? &pool[i] : NULL;
    }
    return NULL;
}

const char *rt_fs_readdir(rt_dir *d)
{
    struct dirent *e;
    while ((e = readdir(d->d)) != NULL)
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, ".."))
            return e->d_name;
    return NULL;
}

void rt_fs_closedir(rt_dir *d)
{
    if (d && d->d) {
        closedir(d->d);
        d->d = NULL;
    }
}
