// The game's file reads during a search. Linked in with --wrap, and used after files_own().
//
// The game loads graphics and sounds from its pk3 files when they are first needed, which can be in
// the middle of an attempt. Two things go wrong with stdio there:
// - the kernel does not fault on a page snap_take() has protected; read() fails with EFAULT, and
// the
//   game goes on without the data;
// - the file position belongs to the kernel, so savestates do not restore it, and forked workers
//   share one.
// So: positions are kept here, in memory that savestates cover, and reads use pread() into pages
// that have been written to first.
#ifndef FILES_H
#define FILES_H
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

size_t __real_fread(void *p, size_t size, size_t n, FILE *f);
int __real_fseek(FILE *f, long off, int whence);
long __real_ftell(FILE *f);
int __real_fclose(FILE *f);

static struct {
    FILE *f;
    long pos;
} g_files[64];
static int g_own_files;

static void files_own(void) {
    g_own_files = 1;
}

static long *file_pos(FILE *f) {
    int hole = -1;
    for (int i = 0; i < 64; i++) {
        if (g_files[i].f == f) return &g_files[i].pos;
        if (!g_files[i].f && hole < 0) hole = i;
    }
    if (hole < 0) {
        dprintf(2, "files: too many open files\n");
        _exit(5);
    }
    g_files[hole].f = f;
    g_files[hole].pos = __real_ftell(f);
    return &g_files[hole].pos;
}

size_t __wrap_fread(void *p, size_t size, size_t n, FILE *f) {
    if (!g_own_files) return __real_fread(p, size, n, f);
    size_t want = size * n, got = 0;
    if (!want) return 0;
    long *pos = file_pos(f);
    volatile char *c = p;
    for (size_t i = 0; i < want; i += 4096)
        c[i] = c[i];
    c[want - 1] = c[want - 1];
    while (got < want) {
        ssize_t r = pread(fileno(f), (char *)p + got, want - got, *pos + got);
        if (r < 0) {
            dprintf(2, "files: a read failed (%d)\n", errno);
            _exit(5);
        }
        if (!r) break;
        got += r;
    }
    *pos += got;
    return got / size;
}

int __wrap_fseek(FILE *f, long off, int whence) {
    if (!g_own_files) return __real_fseek(f, off, whence);
    long *pos = file_pos(f), base = 0;
    if (whence == SEEK_CUR) base = *pos;
    if (whence == SEEK_END) {
        struct stat st;
        if (fstat(fileno(f), &st)) return -1;
        base = st.st_size;
    }
    if (base + off < 0) return -1;
    *pos = base + off;
    return 0;
}

long __wrap_ftell(FILE *f) {
    return g_own_files ? *file_pos(f) : __real_ftell(f);
}

int __wrap_fclose(FILE *f) {
    for (int i = 0; i < 64; i++)
        if (g_files[i].f == f) g_files[i].f = NULL;
    return __real_fclose(f);
}
#endif
