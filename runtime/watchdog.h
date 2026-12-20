/* Freeze watchdog and Ctrl-C (runtime/watchdog.c) */
#ifndef FOTR_WATCHDOG_H
#define FOTR_WATCHDOG_H
#include <stdio.h>

/* Start the watchdog thread and take over SIGINT/SIGTERM (call before SDL_Init: SDL is told to leave them alone). */
void watchdog_init(void);
/* Set by Ctrl-C: the window loop returns as if the window were closed */
int watchdog_quit_requested(void);
/* Write the full report (renderer, guest threads, kernel calls, every host thread's stack) to f */
void watchdog_report(FILE *f, const char *reason);

#endif
