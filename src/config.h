// Settings files, such as examples/gfz1.conf: one "key = value" per line, and '#' starts a comment.
// The same key=value on the command line replaces what the file says.
#ifndef CONFIG_H
#define CONFIG_H
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CFG_MAX 64 // most settings
typedef struct {
    char key[CFG_MAX][48], val[CFG_MAX][512];
    int used[CFG_MAX]; // 1 once the program has asked for this setting
    int n;             // number of settings
} config_t;

// Reads one line. Returns 0 when it is neither empty nor a "key = value" pair.
static int cfg_line(config_t *c, const char *line) {
    char text[640];
    snprintf(text, sizeof text, "%s", line);
    char *comment = strchr(text, '#');
    if (comment) *comment = 0;
    char *key = text + strspn(text, " \t\r\n");
    if (!*key) return 1;
    char *equals = strchr(key, '=');
    if (!equals || equals == key) return 0;
    *equals = 0;
    char *value = equals + 1 + strspn(equals + 1, " \t");
    for (char *end = key + strlen(key); end > key && strchr(" \t", end[-1]);)
        *--end = 0;
    for (char *end = value + strlen(value); end > value && strchr(" \t\r\n", end[-1]);)
        *--end = 0;
    int i = 0;
    while (i < c->n && strcmp(c->key[i], key))
        i++;
    if (i == CFG_MAX) return 0;
    if (i == c->n) c->n++;
    snprintf(c->key[i], sizeof c->key[i], "%s", key);
    snprintf(c->val[i], sizeof c->val[i], "%s", value);
    return 1;
}

// Reads a settings file. Returns 0 when it is missing or has a line that cannot be read.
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

// The value of a setting as text, or `def` when it is not set.
static const char *cfg_str(config_t *c, const char *key, const char *def) {
    for (int i = 0; i < c->n; i++)
        if (!strcmp(c->key[i], key)) {
            c->used[i] = 1;
            return c->val[i];
        }
    return def;
}

// The value of a setting as a number, or `def` when it is not set.
static double cfg_num(config_t *c, const char *key, double def) {
    const char *s = cfg_str(c, key, NULL);
    return s ? atof(s) : def;
}

// Prints the settings the program never asked for, and returns how many there are: a misspelt one
// must not be ignored silently. Call it after every setting has been read.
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
