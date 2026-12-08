// A savestate inside the running program. It takes about 0.1 ms to load, so a search can try
// thousands of inputs a second.
//
// How it works: memory is divided into pages (4 KB each on most PCs). snap_take() makes all of the
// game's memory read-only. The first time the game then writes to a page, the system calls
// snap_fault(), which keeps a copy of the page as it was and allows the write. snap_load() copies
// those pages back. A frame only changes a small part of the memory, so little has to be copied.
//
// Rules for code that uses it:
// - Loading does not rewind memory from shared_memory(), or the main stack. Whatever has to survive
//   a load, such as results and the random generator, goes into shared memory.
// - A global variable that is read after a load has to be volatile if the compiler might keep it in
//   a register, because a load does not change registers.
// - Call snap_reexec() first in main().
#ifndef SNAP_H
#define SNAP_H
#include <fcntl.h>
#include <malloc.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#define SNAP_MAX 60000 // most pages that may change between a take and a load
typedef struct {
    unsigned long page[SNAP_MAX];       // addresses of the pages changed since snap_take()
    int changed;                        // how many
    unsigned long from[4096], to[4096]; // the memory areas the savestate covers
    int areas;
    char fault_stack[65536]; // snap_fault() runs on a stack of its own
} snap_t;
static snap_t *g_snap;
static char *g_copies;       // the changed pages as they were, in the same order as snap_t.page
static unsigned long g_page; // 4 KB on x86-64; 4, 16 or 64 KB on aarch64

// Zeroed memory that all worker processes see, and that loading a savestate does not rewind.
static void *shared_memory(size_t bytes) {
    void *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS | MAP_NORESERVE,
                   -1, 0);
    if (p == MAP_FAILED) {
        perror("mmap");
        _exit(4);
    }
    return p;
}

// Prepares the program for savestates. glibc has a small memory area (rseq) that the kernel itself
// writes to, and the kernel cannot wait for snap_fault(). It can only be turned off when a program
// starts, so this starts the program again with it off.
static void snap_reexec(char **argv) {
    if (!getenv("GLIBC_TUNABLES")) {
        setenv("GLIBC_TUNABLES", "glibc.pthread.rseq=0", 1);
        execv("/proc/self/exe", argv);
    }
    // malloc must not give memory back to the system between a take and a load
    mallopt(M_TRIM_THRESHOLD, -1);
    mallopt(M_MMAP_MAX, 0);
    mallopt(M_TOP_PAD, 4 << 20);
}

// Calls the kernel directly. The C library's functions also write to `errno`, which may be in a
// read-only page.
static long snap_syscall(long n, long a, long b, long c) {
#if defined(__x86_64__)
    long r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c) : "rcx", "r11", "memory");
    return r;
#elif defined(__aarch64__)
    register long x8 __asm__("x8") = n, x0 __asm__("x0") = a, x1 __asm__("x1") = b,
                     x2 __asm__("x2") = c;
    __asm__ volatile("svc 0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2) : "memory", "cc");
    return x0;
#else
#error "x86-64 and aarch64 only"
#endif
}

// The system calls this when the game writes to a read-only page: keep a copy, then allow the
// write. If the address is not in an area the savestate covers, it is a real crash.
static void snap_fault(int sig, siginfo_t *info, void *context) {
    (void)sig, (void)context;
    unsigned long page = (unsigned long)info->si_addr & ~(g_page - 1);
    int covered = 0;
    for (int i = 0; i < g_snap->areas && !covered; i++)
        covered = page >= g_snap->from[i] && page < g_snap->to[i];
    if (!covered || g_snap->changed >= SNAP_MAX) {
        static const char message[] = "snap: a real fault, or too many pages\n";
        snap_syscall(SYS_write, 2, (long)message, sizeof message - 1);
        snap_syscall(SYS_exit_group, 139, 0, 0);
    }
    volatile unsigned long *copy = (volatile unsigned long *)(g_copies + g_snap->changed * g_page);
    const unsigned long *original = (const unsigned long *)page;
    for (unsigned long i = 0; i < g_page / sizeof *copy; i++)
        copy[i] = original[i];
    g_snap->page[g_snap->changed++] = page;
    snap_syscall(SYS_mprotect, page, g_page, PROT_READ | PROT_WRITE);
}

// Makes room for the copies. Call it once in each process, after fork(), so that every worker has
// its own savestate.
static void snap_alloc(void) {
    g_snap = shared_memory(sizeof *g_snap);
    g_page = sysconf(_SC_PAGESIZE);
    g_copies = shared_memory(SNAP_MAX * g_page);
}

// Takes the savestate. There is only one per process.
static void snap_take(void) {
    static char text[1 << 20];
    int file = open("/proc/self/maps", O_RDONLY), length = 0, got;
    while ((got = read(file, text + length, sizeof text - 1 - length)) > 0)
        length += got;
    text[length] = 0;
    close(file);
    // cover all memory that is private to this process and can be written to, but not the stack
    g_snap->changed = g_snap->areas = 0;
    for (char *line = text, *line_end; *line && (line_end = strchr(line, '\n'));
         line = line_end + 1) {
        unsigned long from, to;
        char rights[8];
        *line_end = 0;
        if (sscanf(line, "%lx-%lx %7s", &from, &to, rights) != 3) continue;
        if (rights[0] == 'r' && rights[1] == 'w' && rights[3] == 'p' && !strstr(line, "[stack]") &&
            !strstr(line, "[v") && g_snap->areas < 4096) {
            g_snap->from[g_snap->areas] = from;
            g_snap->to[g_snap->areas++] = to;
        }
    }
    // have the system call snap_fault() when a read-only page is written to
    stack_t stack = {.ss_sp = g_snap->fault_stack, .ss_size = sizeof g_snap->fault_stack};
    sigaltstack(&stack, NULL);
    struct sigaction action;
    memset(&action, 0, sizeof action);
    action.sa_sigaction = snap_fault;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &action, NULL);
    long failed = 0;
    for (int i = 0; i < g_snap->areas; i++)
        failed |=
            snap_syscall(SYS_mprotect, g_snap->from[i], g_snap->to[i] - g_snap->from[i], PROT_READ);
    if (failed || g_snap->areas < 5) {
        dprintf(2, "snap: take failed\n");
        _exit(4);
    }
}

// Loads the savestate: puts back every page that changed since snap_take().
static void snap_load(void) {
    for (int i = 0; i < g_snap->changed; i++) {
        void *page = (void *)g_snap->page[i];
        const void *copy = g_copies + i * g_page;
#ifdef __x86_64__
        unsigned long count = g_page / 8;
        __asm__ volatile("rep movsq" : "+D"(page), "+S"(copy), "+c"(count)::"memory");
#else
        memcpy(page, copy, g_page);
        __asm__ volatile("" ::: "memory");
#endif
    }
}
#endif
