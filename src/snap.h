// In-process savestate. After snap_take(), the first write to any page faults and keeps a copy of
// it; snap_load() copies the changed pages back.
//
// Not part of the state: MAP_SHARED memory and the main stack. Anything that must survive
// snap_load() (random generator, results) has to live in shared memory. Anything in a global that
// the compiler might keep in a register across snap_load() has to be volatile.
//
// glibc's rseq area is written by the kernel, which cannot take the fault, so it has to be off:
// call snap_reexec() first in main().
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

#define SNAP_MAX 60000
typedef struct {
    unsigned long addr[SNAP_MAX];
    int n;
    unsigned long lo[4096], hi[4096];
    int nr;
    char alt[65536];
} snap_t;
static snap_t *SN;
static char *SNP;
static unsigned long g_page; // 4 KB on x86-64; 4, 16 or 64 KB on aarch64

static void *shared(size_t bytes) {
    void *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS | MAP_NORESERVE,
                   -1, 0);
    if (p == MAP_FAILED) {
        perror("mmap");
        _exit(4);
    }
    return p;
}

static void snap_reexec(char **argv) {
    if (!getenv("GLIBC_TUNABLES")) {
        setenv("GLIBC_TUNABLES", "glibc.pthread.rseq=0", 1);
        execv("/proc/self/exe", argv);
    }
    // the heap must not give memory back to the kernel between a take and a load
    mallopt(M_TRIM_THRESHOLD, -1);
    mallopt(M_MMAP_MAX, 0);
    mallopt(M_TOP_PAD, 4 << 20);
}

// libc's wrappers write errno, which is in a protected page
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

static void snap_fault(int sig, siginfo_t *si, void *u) {
    (void)sig, (void)u;
    unsigned long a = (unsigned long)si->si_addr & ~(g_page - 1);
    int ok = 0;
    for (int i = 0; i < SN->nr && !ok; i++)
        ok = a >= SN->lo[i] && a < SN->hi[i];
    if (!ok || SN->n >= SNAP_MAX) {
        static const char m[] = "snap: a real fault, or too many pages\n";
        snap_syscall(SYS_write, 2, (long)m, sizeof m - 1);
        snap_syscall(SYS_exit_group, 139, 0, 0);
    }
    volatile unsigned long *d = (volatile unsigned long *)(SNP + SN->n * g_page);
    const unsigned long *s = (const unsigned long *)a;
    for (unsigned long i = 0; i < g_page / sizeof *d; i++)
        d[i] = s[i];
    SN->addr[SN->n++] = a;
    snap_syscall(SYS_mprotect, a, g_page, PROT_READ | PROT_WRITE);
}

// Once per process, after fork(): the copies are private to it.
static void snap_alloc(void) {
    SN = shared(sizeof *SN);
    g_page = sysconf(_SC_PAGESIZE);
    SNP = shared(SNAP_MAX * g_page);
}

static void snap_take(void) {
    static char buf[1 << 20];
    int fd = open("/proc/self/maps", O_RDONLY), n = 0, r;
    while ((r = read(fd, buf + n, sizeof buf - 1 - n)) > 0)
        n += r;
    buf[n] = 0;
    close(fd);
    SN->n = SN->nr = 0;
    for (char *p = buf, *e; *p && (e = strchr(p, '\n')); p = e + 1) {
        unsigned long lo, hi;
        char pr[8];
        *e = 0;
        if (sscanf(p, "%lx-%lx %7s", &lo, &hi, pr) != 3) continue;
        if (pr[0] == 'r' && pr[1] == 'w' && pr[3] == 'p' && !strstr(p, "[stack]") &&
            !strstr(p, "[v") && SN->nr < 4096) {
            SN->lo[SN->nr] = lo;
            SN->hi[SN->nr++] = hi;
        }
    }
    stack_t ss = {.ss_sp = SN->alt, .ss_size = sizeof SN->alt};
    sigaltstack(&ss, NULL);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = snap_fault;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &sa, NULL);
    long bad = 0;
    for (int i = 0; i < SN->nr; i++)
        bad |= snap_syscall(SYS_mprotect, SN->lo[i], SN->hi[i] - SN->lo[i], PROT_READ);
    if (bad || SN->nr < 5) {
        dprintf(2, "snap: take failed\n");
        _exit(4);
    }
}

static void snap_load(void) {
    for (int i = 0; i < SN->n; i++) {
        void *d = (void *)SN->addr[i];
        const void *s = SNP + i * g_page;
#ifdef __x86_64__
        unsigned long c = g_page / 8;
        __asm__ volatile("rep movsq" : "+D"(d), "+S"(s), "+c"(c)::"memory");
#else
        memcpy(d, s, g_page);
        __asm__ volatile("" ::: "memory");
#endif
    }
}
#endif
