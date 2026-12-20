/* See debuglog.h */
#include "debuglog.h"
#include <pthread.h>
#include <stdio.h>
#include <string.h>

#define KEEP 16
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static char ring[KEEP][DEBUGLOG_LINE];
static uint32_t count;
static char partial[DEBUGLOG_LINE];      /* the line being built, with its source */
static size_t partial_len;
static char partial_src[16];

static void finish_line(void) {
    partial[partial_len] = 0;
    fprintf(stderr, "[%s] %s\n", partial_src, partial);
    snprintf(ring[count % KEEP], DEBUGLOG_LINE, "%s: %s", partial_src, partial);
    count++;
    partial_len = 0;
}

void debuglog_add(const char *source, const char *text) {
    pthread_mutex_lock(&lock);
    if (partial_len && strcmp(partial_src, source)) finish_line();
    snprintf(partial_src, sizeof partial_src, "%s", source);
    for (const char *p = text; *p; p++) {
        if (*p == '\n') { finish_line(); continue; }
        if (*p == '\r') continue;
        if (partial_len < DEBUGLOG_LINE - 1) partial[partial_len++] = *p;
    }
    pthread_mutex_unlock(&lock);
}

int debuglog_last(char out[][DEBUGLOG_LINE], int max, uint32_t *total) {
    pthread_mutex_lock(&lock);
    int n = (int)(count < KEEP ? count : KEEP);
    if (n > max) n = max;
    for (int i = 0; i < n; i++) memcpy(out[i], ring[(count - (uint32_t)n + (uint32_t)i) % KEEP], DEBUGLOG_LINE);
    if (total) *total = count;
    pthread_mutex_unlock(&lock);
    return n;
}
