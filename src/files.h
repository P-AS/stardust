// Makes the game's file reads work together with savestates.
//
// The game loads graphics and sounds from its pk3 files when they are first needed, and that can be
// in the middle of an attempt. The normal file functions then go wrong in two ways:
// - The system cannot read a file into memory that snap_take() has made read-only. The read fails,
//   and the game goes on without the data.
// - The system remembers how far a file has been read. A savestate does not rewind that, and all
//   workers share it.
//
// So after files_own(), our versions are used. They remember the position in normal memory, which
// savestates do cover, and write to the memory once before reading into it, which makes it
// writable.
//
// The linker sends the game's calls here: its --wrap option turns fread() into __wrap_fread(), and
// __real_fread() is the original.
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
    long pos; // the next byte to read
} g_files[64];
static int g_own_files; // 1: use our versions

// From now on, use our versions.
static void files_own(void) {
    g_own_files = 1;
}

// Our position in this file. A file that is new here starts where the system had it.
static long *file_pos(FILE *f) {
    int unused = -1;
    for (int i = 0; i < 64; i++) {
        if (g_files[i].f == f) return &g_files[i].pos;
        if (!g_files[i].f && unused < 0) unused = i;
    }
    if (unused < 0) {
        dprintf(2, "files: too many open files\n");
        _exit(5);
    }
    g_files[unused].f = f;
    g_files[unused].pos = __real_ftell(f);
    return &g_files[unused].pos;
}

size_t __wrap_fread(void *to, size_t size, size_t n, FILE *f) {
    if (!g_own_files) return __real_fread(to, size, n, f);
    size_t want = size * n, got = 0;
    if (!want) return 0;
    long *pos = file_pos(f);
    // write to every page once, so that snap_fault() makes it writable
    volatile char *touch = to;
    for (size_t i = 0; i < want; i += 4096)
        touch[i] = touch[i];
    touch[want - 1] = touch[want - 1];
    while (got < want) {
        ssize_t bytes = pread(fileno(f), (char *)to + got, want - got, *pos + got);
        if (bytes < 0) {
            dprintf(2, "files: a read failed (%d)\n", errno);
            _exit(5);
        }
        if (!bytes) break;
        got += bytes;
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
