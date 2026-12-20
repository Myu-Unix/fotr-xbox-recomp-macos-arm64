/* The settings file, ./fotr.ini: see config.h.
 *
 * Format: `key = value` lines; `#` or `;` start a comment line; blank lines and `[section]` lines are ignored. Only the
 * keys below are read; the developer switches (FOTR_TRACE, FOTR_WARP, ...) stay environment-only. A missing file is
 * created from the template, so a first run leaves an annotated file to edit. Written back by config_set: the key's
 * line is replaced (or its commented-out line, or a new line is appended), through a temporary file and a rename. */
#include "config.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *const keys[] = {
    "disc", "hdd", "lang", "60fps", "widescreen", "scale", "skip_movies", "bilbo", "overlay", "debuglog", "window",
};
enum { NKEYS = sizeof keys / sizeof *keys };

static const char template_text[] =
    "# FOTR port settings, read at start. The F2 menu writes its changes here.\n"
    "# An environment variable FOTR_<KEY> overrides a line for one run, e.g. FOTR_60FPS=1 build/bin/fotr\n"
    "\n"
    "# The extracted game disc: the folder that holds Default.xbe (a command-line argument overrides it)\n"
    "disc = unpackedISO\n"
    "# The Xbox hard disk: saved games and the game's cache\n"
    "hdd = build/hdd\n"
    "\n"
    "# The system language: en, de, fr, es or it (subtitles, voices, menus, movies). Applies at the next start\n"
    "lang = en\n"
    "\n"
    "# 0: 30 FPS, as the original (the default); 1: 60 FPS (experimental: gameplay timing at 60 is not fully tested)\n"
    "60fps = 0\n"
    "# 1: the game's own 16:9 mode; 0: 4:3\n"
    "widescreen = 0\n"
    "# 1: skip the logo movies and cutscenes (the main menu's movies still play)\n"
    "skip_movies = 0\n"
    "# 1: play as Bilbo (Frodo's model swapped for Bilbo's, a toy; needs `make bilbo`). Applies at the next start\n"
    "bilbo = 0\n"
    "\n"
    "# The info overlay (F1) and the debug log panel: 1 shown, 0 hidden\n"
    "overlay = 1\n"
    "debuglog = 0\n";

static char *lines[512];          /* the file's lines, without their newline */
static int nlines;
static char *values[NKEYS];       /* the file's value per key, or NULL */
static int changed[NKEYS];        /* set by config_set this run: the file's value wins over the environment */

static int key_index(const char *k, size_t n) {
    for (int i = 0; i < NKEYS; i++)
        if (strlen(keys[i]) == n && !strncasecmp(keys[i], k, n)) return i;
    return -1;
}

static void env_name(char *out, size_t size, const char *key) {
    size_t n = snprintf(out, size, "FOTR_%s", key);
    for (size_t i = 5; i < n && i < size; i++) out[i] = (char)toupper((unsigned char)out[i]);
}

/* A line `key = value`: the key's index and where its value starts and ends; -1 if not a setting line. With
 * commented, a line `# key = value` also counts (the template's or the user's commented-out setting). */
static int parse_line(const char *s, int commented, const char **v0, const char **v1) {
    while (isspace((unsigned char)*s)) s++;
    if (*s == '#' || *s == ';') {
        if (!commented) return -1;
        s++;
        while (isspace((unsigned char)*s)) s++;
    }
    const char *k0 = s;
    while (*s && (isalnum((unsigned char)*s) || *s == '_')) s++;
    const char *k1 = s;
    while (*s == ' ' || *s == '\t') s++;
    if (*s != '=' || k1 == k0) return -1;
    int i = key_index(k0, (size_t)(k1 - k0));
    if (i < 0) return -2;
    s++;
    while (*s == ' ' || *s == '\t') s++;
    const char *e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1])) e--;
    *v0 = s; *v1 = e;
    return i;
}

static void add_line(const char *s, size_t n) {
    if (nlines >= (int)(sizeof lines / sizeof *lines)) return;
    lines[nlines] = malloc(n + 1);
    memcpy(lines[nlines], s, n);
    lines[nlines][n] = 0;
    nlines++;
}

static void read_text(const char *text) {
    for (const char *s = text; *s;) {
        const char *e = strchr(s, '\n');
        size_t n = e ? (size_t)(e - s) : strlen(s);
        if (n && s[n - 1] == '\r') n--;
        add_line(s, n);
        s = e ? e + 1 : s + n;
    }
}

static int write_file(void) {
    FILE *f = fopen(CONFIG_FILE ".tmp", "w");
    if (!f) { perror("[config] " CONFIG_FILE ".tmp"); return -1; }
    for (int i = 0; i < nlines; i++) fprintf(f, "%s\n", lines[i]);
    if (fclose(f) || rename(CONFIG_FILE ".tmp", CONFIG_FILE)) { perror("[config] " CONFIG_FILE); return -1; }
    return 0;
}

void config_load(void) {
    FILE *f = fopen(CONFIG_FILE, "rb");
    if (f) {
        fseek(f, 0, SEEK_END);
        long size = ftell(f);
        fseek(f, 0, SEEK_SET);
        char *text = calloc(1, size > 0 ? (size_t)size + 1 : 1);
        if (size > 0 && fread(text, 1, (size_t)size, f) != (size_t)size) size = 0;
        fclose(f);
        read_text(text);
        free(text);
    } else {
        read_text(template_text);
        if (!write_file()) fprintf(stderr, "[config] wrote the default settings to ./" CONFIG_FILE "\n");
    }
    for (int i = 0; i < nlines; i++) {
        const char *v0, *v1;
        int k = parse_line(lines[i], 0, &v0, &v1);
        if (k == -2) fprintf(stderr, "[config] " CONFIG_FILE " line %d: unknown setting: %s\n", i + 1, lines[i]);
        if (k < 0) continue;
        free(values[k]);
        values[k] = strndup(v0, (size_t)(v1 - v0));
    }
    for (int k = 0; k < NKEYS; k++) {
        if (!values[k]) continue;
        char name[64];
        env_name(name, sizeof name, keys[k]);
        setenv(name, values[k], 0);                  /* an environment variable already set wins */
    }
}

const char *config_get(const char *key) {
    int k = key_index(key, strlen(key));
    if (k >= 0 && changed[k]) return values[k];
    char name[64];
    env_name(name, sizeof name, key);
    const char *e = getenv(name);
    if (e) return e;
    return k >= 0 ? values[k] : NULL;
}

void config_set(const char *key, const char *value) {
    int k = key_index(key, strlen(key));
    if (k < 0) { fprintf(stderr, "[config] not a setting: %s\n", key); return; }
    /* no setenv: other threads may read the environment meanwhile; config_get prefers this value now */
    changed[k] = 1;
    free(values[k]);
    values[k] = strdup(value);
    char line[256];
    snprintf(line, sizeof line, "%s = %s", keys[k], value);
    int at = -1, commented_at = -1;
    for (int i = 0; i < nlines; i++) {
        const char *v0, *v1;
        if (parse_line(lines[i], 0, &v0, &v1) == k) at = i;
        else if (commented_at < 0 && parse_line(lines[i], 1, &v0, &v1) == k) commented_at = i;
    }
    if (at < 0) at = commented_at;
    if (at >= 0) { free(lines[at]); lines[at] = strdup(line); }
    else add_line(line, strlen(line));
    write_file();
}

void config_set_int(const char *key, int value) {
    char s[16];
    snprintf(s, sizeof s, "%d", value);
    config_set(key, s);
}
