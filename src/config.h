// "key = value" files; '#' starts a comment. Command-line key=value pairs override the file.
#ifndef CONFIG_H
#define CONFIG_H
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CFG_MAX 64
typedef struct {
    char key[CFG_MAX][48], val[CFG_MAX][512];
    int used[CFG_MAX], n;
} config_t;

// Returns 0 when the line is neither empty nor a key = value pair.
static int cfg_line(config_t *c, const char *line) {
    char buf[640];
    snprintf(buf, sizeof buf, "%s", line);
    char *h = strchr(buf, '#');
    if (h) *h = 0;
    char *p = buf + strspn(buf, " \t\r\n");
    if (!*p) return 1;
    char *eq = strchr(p, '=');
    if (!eq || eq == p) return 0;
    *eq = 0;
    char *v = eq + 1 + strspn(eq + 1, " \t");
    for (char *e = p + strlen(p); e > p && strchr(" \t", e[-1]);)
        *--e = 0;
    for (char *e = v + strlen(v); e > v && strchr(" \t\r\n", e[-1]);)
        *--e = 0;
    int i = 0;
    while (i < c->n && strcmp(c->key[i], p))
        i++;
    if (i == CFG_MAX) return 0;
    if (i == c->n) c->n++;
    snprintf(c->key[i], sizeof c->key[i], "%s", p);
    snprintf(c->val[i], sizeof c->val[i], "%s", v);
    return 1;
}

static int cfg_file(config_t *c, const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char line[640];
    int ok = 1;
    while (fgets(line, sizeof line, f))
        if (!cfg_line(c, line)) {
            fprintf(stderr, "%s: cannot read: %s", path, line);
            ok = 0;
        }
    fclose(f);
    return ok;
}

static const char *cfg_str(config_t *c, const char *key, const char *def) {
    for (int i = 0; i < c->n; i++)
        if (!strcmp(c->key[i], key)) {
            c->used[i] = 1;
            return c->val[i];
        }
    return def;
}

static double cfg_num(config_t *c, const char *key, double def) {
    const char *s = cfg_str(c, key, NULL);
    return s ? atof(s) : def;
}

// A misspelt key must not be ignored silently. Call after every key has been read.
static int cfg_unknown(const config_t *c) {
    int bad = 0;
    for (int i = 0; i < c->n; i++)
        if (!c->used[i]) {
            fprintf(stderr, "unknown setting: %s\n", c->key[i]);
            bad++;
        }
    return bad;
}
#endif
