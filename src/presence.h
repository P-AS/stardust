// Discord Rich Presence: shows in the Discord app what the search is doing, for example
//
//   route: Greenflower 1
//   best: finish on frame 598, step 12 at frame 450
//
// It is off unless the settings file has `discord = <application id>`; README.md says where to get
// one.
//
// How it works. The Discord app on this computer listens on a Unix socket called `discord-ipc-0`
// (or -1 up to -9) in the user's runtime folder. A program connects to it and sends "frames": a
// header of two 32-bit numbers (what kind of frame it is, and how many bytes follow), then text in
// JSON.
//
//   1. presence_update() connects the first time it is called and sends a "handshake" frame that
//      holds the application id. Discord answers with a "READY" frame, which this waits for, for at
//      most a third of a second.
//   2. Then it sends a "SET_ACTIVITY" frame with the two lines of text. Discord shows them as the
//      user's status.
//   3. Every later call sends a new one, but not more often than every 15 seconds, because Discord
//      ignores programs that update faster.
//
// The search comes first, always. Nothing here waits for Discord for longer than that third of a
// second, and that only when connecting. If Discord is not running, or anything fails, the status
// is dropped and one new try follows a minute later. Only the main process of a tool may call
// this, never a worker: workers are copies of it, and two programs must not speak on one socket.
// No library is needed, only the socket functions of the system.
#ifndef PRESENCE_H
#define PRESENCE_H
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define PRESENCE_MIN_GAP 15   // seconds between two statuses
#define PRESENCE_RETRY 60     // seconds between tries to connect
#define PRESENCE_MAX_TEXT 120 // bytes in one line of the status; Discord allows 128

// Frame kinds (the first number of the header).
enum {
    PRESENCE_HANDSHAKE = 0,
    PRESENCE_FRAME = 1,
    PRESENCE_CLOSE = 2,
    PRESENCE_PING = 3,
    PRESENCE_PONG = 4
};

typedef struct {
    int enabled;                // 1 once presence_start() was given an application id
    int fd;                     // the socket, or -1 when not connected
    int ready;                  // 1 once Discord has answered the handshake
    int told_shown;             // 1 once Discord has accepted a status
    int told_missing;           // 1 once "Discord is not running" has been printed
    char client_id[32];         // the application id, as text
    double retry_at, last_sent; // seconds on presence_clock(); 0: never
    time_t started;             // when the search began: Discord shows the time since then
    unsigned nonce;             // counts statuses; every request needs its own number
    char in[4096];              // bytes received and not yet read as frames
    size_t in_size;
} presence_t;

// Asks the kernel for the time directly. The tools cannot use time() or clock_gettime() for this:
// the SRB2 core gives the game a fixed date, so that replays come out the same (time() returned a
// day in 1999, and Discord showed 27 years of searching), and clock_gettime() can read memory that
// snap_take() has made read-only.
static struct timespec presence_kernel_time(clockid_t which) {
    struct timespec t = {0};
    syscall(SYS_clock_gettime, which, &t);
    return t;
}

// Seconds from some fixed point, always increasing.
static double presence_clock(void) {
    struct timespec t = presence_kernel_time(CLOCK_MONOTONIC);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

// Writes the 8-byte header and the text into `out` (which must hold 8 bytes more than the text):
// the kind, then the length of the text, both as 32-bit numbers with the least significant byte
// first. Returns the total size.
static size_t presence_frame(char *out, uint32_t kind, const char *text) {
    uint32_t length = strlen(text);
    for (int i = 0; i < 4; i++) {
        out[i] = kind >> (8 * i);
        out[4 + i] = length >> (8 * i);
    }
    memcpy(out + 8, text, length);
    return 8 + (size_t)length;
}

// Copies `text` into `out` (of `size` bytes) as the inside of a JSON string: quotes, backslashes
// and control characters get a backslash form. Stops at `max_bytes` of input, never in the middle
// of a multi-byte UTF-8 letter. Returns the length written, without the ending 0.
static size_t presence_escape(char *out, size_t size, const char *text, size_t max_bytes) {
    size_t length = strlen(text), n = 0;
    if (length > max_bytes) {
        length = max_bytes;
        while (length && ((unsigned char)text[length] & 0xC0) == 0x80)
            length--; // the cut would fall inside a letter: cut before it
    }
    for (size_t i = 0; i < length; i++) {
        unsigned char c = text[i];
        char piece[8];
        if (c == '"' || c == '\\')
            snprintf(piece, sizeof piece, "\\%c", c);
        else if (c < 0x20)
            snprintf(piece, sizeof piece, "\\u%04x", c);
        else
            snprintf(piece, sizeof piece, "%c", c);
        size_t piece_length = strlen(piece);
        if (n + piece_length + 1 > size) break;
        memcpy(out + n, piece, piece_length);
        n += piece_length;
    }
    out[n] = 0;
    return n;
}

// Makes the JSON of a SET_ACTIVITY request. `pid` is the process that owns the status, `started` is
// when it began (seconds since 1970; 0: no clock), and `nonce` is a number that is different for
// every request. Returns the length, or 0 if `size` is too small.
static size_t presence_activity(char *out, size_t size, int pid, const char *details,
                                const char *state, time_t started, unsigned nonce) {
    char d[2 * PRESENCE_MAX_TEXT + 8], s[2 * PRESENCE_MAX_TEXT + 8], clock[64] = "";
    presence_escape(d, sizeof d, details, PRESENCE_MAX_TEXT);
    presence_escape(s, sizeof s, state, PRESENCE_MAX_TEXT);
    if (started)
        snprintf(clock, sizeof clock, ",\"timestamps\":{\"start\":%lld}", (long long)started);
    int n =
        snprintf(out, size,
                 "{\"cmd\":\"SET_ACTIVITY\",\"args\":{\"pid\":%d,\"activity\":{\"details\":\"%s\","
                 "\"state\":\"%s\"%s}},\"nonce\":\"%u-%d\"}",
                 pid, d, s, clock, nonce, pid);
    return n > 0 && (size_t)n < size ? (size_t)n : 0;
}

// Closes the connection. A new one is tried `PRESENCE_RETRY` seconds later.
static void presence_drop(presence_t *p) {
    if (p->fd >= 0) close(p->fd);
    p->fd = -1;
    p->ready = 0;
    p->in_size = 0;
    p->retry_at = presence_clock() + PRESENCE_RETRY;
}

// Sends one frame. A frame is small and the socket's buffer is empty, so this either goes out whole
// at once or something is wrong. Returns 0 on failure, and then drops the connection.
static int presence_send(presence_t *p, uint32_t kind, const char *text) {
    char buffer[2048];
    if (strlen(text) + 8 > sizeof buffer) return 0;
    size_t n = presence_frame(buffer, kind, text);
    if (send(p->fd, buffer, n, MSG_NOSIGNAL | MSG_DONTWAIT) != (ssize_t)n) {
        presence_drop(p);
        return 0;
    }
    return 1;
}

// Looks at one frame that Discord sent: notes READY, answers a ping, reports an error.
static void presence_read_frame(presence_t *p, uint32_t kind, const char *text) {
    if (kind == PRESENCE_PING) {
        presence_send(p, PRESENCE_PONG, text);
    } else if (kind == PRESENCE_CLOSE || strstr(text, "\"evt\":\"ERROR\"")) {
        const char *message = strstr(text, "\"message\"");
        printf("discord: refused: %s\n", message ? message : text);
        fflush(stdout);
        if (kind == PRESENCE_CLOSE || !p->ready) presence_drop(p);
    } else if (strstr(text, "\"cmd\":\"SET_ACTIVITY\"")) {
        if (!p->told_shown) printf("discord: status accepted\n");
        p->told_shown = 1;
        fflush(stdout);
    } else if (strstr(text, "\"evt\":\"READY\"")) {
        p->ready = 1;
        printf("discord: connected\n");
        fflush(stdout);
    }
}

// Reads what Discord has sent, waiting at most `wait_ms` milliseconds for the first bytes, and
// handles every complete frame.
static void presence_listen(presence_t *p, int wait_ms) {
    struct pollfd watch = {p->fd, POLLIN, 0};
    while (p->fd >= 0 && poll(&watch, 1, wait_ms) > 0) {
        wait_ms = 0;
        ssize_t got = recv(p->fd, p->in + p->in_size, sizeof p->in - 1 - p->in_size, MSG_DONTWAIT);
        if (got <= 0) { // 0: Discord closed the connection
            presence_drop(p);
            return;
        }
        p->in_size += got;
        for (;;) {
            uint32_t kind = 0, length = 0;
            if (p->in_size < 8) break;
            for (int i = 0; i < 4; i++) {
                kind |= (uint32_t)(unsigned char)p->in[i] << (8 * i);
                length |= (uint32_t)(unsigned char)p->in[4 + i] << (8 * i);
            }
            if (length > sizeof p->in - 9) { // too big to be an answer to us
                presence_drop(p);
                return;
            }
            if (p->in_size < 8 + (size_t)length) break;
            char text[sizeof p->in];
            memcpy(text, p->in + 8, length);
            text[length] = 0;
            memmove(p->in, p->in + 8 + length, p->in_size - 8 - length);
            p->in_size -= 8 + length;
            presence_read_frame(p, kind, text);
            if (p->fd < 0) return;
        }
    }
}

// Tries to connect to Discord and say hello. Returns 1 when the handshake is sent.
static int presence_connect(presence_t *p) {
    const char *dirs[] = {getenv("XDG_RUNTIME_DIR"), getenv("TMPDIR"), getenv("TMP"),
                          getenv("TEMP"), "/tmp"};
    // Discord installed as a Flatpak or Snap keeps its socket in a folder of its own
    static const char *const inside[] = {"", "/app/com.discordapp.Discord", "/snap.discord"};
    for (int number = 0; number < 10; number++)
        for (size_t d = 0; d < sizeof dirs / sizeof *dirs; d++)
            for (size_t k = 0; dirs[d] && *dirs[d] && k < sizeof inside / sizeof *inside; k++) {
                struct sockaddr_un address = {.sun_family = AF_UNIX};
                int length = snprintf(address.sun_path, sizeof address.sun_path,
                                      "%s%s/discord-ipc-%d", dirs[d], inside[k], number);
                if (length < 0 || (size_t)length >= sizeof address.sun_path) continue;
                int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
                if (fd < 0) continue;
                if (connect(fd, (struct sockaddr *)&address, sizeof address)) {
                    close(fd);
                    continue;
                }
                p->fd = fd;
                char hello[128];
                snprintf(hello, sizeof hello, "{\"v\":1,\"client_id\":\"%s\"}", p->client_id);
                return presence_send(p, PRESENCE_HANDSHAKE, hello);
            }
    return 0;
}

// Turns presence on for this tool. `client_id` is the setting `discord`; NULL or "" keeps it off.
// Call it once, in the main process, when the search starts.
static void presence_start(presence_t *p, const char *client_id) {
    memset(p, 0, sizeof *p);
    p->fd = -1;
    p->started = presence_kernel_time(CLOCK_REALTIME).tv_sec; // seconds since 1970
    if (!client_id || !*client_id) return;
    for (const char *c = client_id; *c; c++)
        if (*c < '0' || *c > '9' || c - client_id > 30) {
            fprintf(stderr, "discord: the application id must be a number, not \"%s\"\n",
                    client_id);
            return;
        }
    snprintf(p->client_id, sizeof p->client_id, "%s", client_id);
    p->enabled = 1;
}

// A name for the stage when the settings do not give one: the settings file's name without its
// folder and ending, so "gfz1b/gfz1.conf" gives "gfz1". The text is allocated and never freed.
static const char *presence_default_name(const char *settings_path) {
    const char *slash = strrchr(settings_path, '/');
    char *name = strdup(slash ? slash + 1 : settings_path);
    char *dot = strrchr(name, '.');
    if (dot && dot != name) *dot = 0;
    return name;
}

// Shows `details` (first line) and `state` (second line) in Discord, if it is time. Call it as
// often as you like, for example after every step: it does nothing when presence is off, when the
// last status is less than 15 seconds old, or when Discord is not there. It never fails loudly.
static void presence_update(presence_t *p, const char *details, const char *state) {
    if (!p->enabled) return;
    double now = presence_clock();
    if (p->fd < 0) {
        if (now < p->retry_at) return;
        if (!presence_connect(p)) {
            if (p->fd >= 0) presence_drop(p);
            p->retry_at = now + PRESENCE_RETRY;
            if (!p->told_missing)
                printf("discord: not running; will try again every %d seconds\n", PRESENCE_RETRY);
            p->told_missing = 1;
            fflush(stdout);
            return;
        }
        presence_listen(p, 300); // the answer to the handshake
    } else {
        presence_listen(p, 0);
    }
    if (p->fd < 0 || !p->ready || (p->last_sent && now - p->last_sent < PRESENCE_MIN_GAP)) return;
    char json[1024];
    if (!presence_activity(json, sizeof json, getpid(), details, state, p->started, ++p->nonce))
        return;
    if (presence_send(p, PRESENCE_FRAME, json)) p->last_sent = now;
}
#endif
