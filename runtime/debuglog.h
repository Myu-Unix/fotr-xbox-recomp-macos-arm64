/* The game's debug output (runtime/debuglog.c): OutputDebugStringA (runtime/xapi.c) and the kernel's DbgPrint
 * (runtime/kernel.c), always echoed to stderr, the last lines kept for the window (runtime/display.c). */
#ifndef FOTR_DEBUGLOG_H
#define FOTR_DEBUGLOG_H
#include <stdint.h>
#define DEBUGLOG_LINE 160
/* Text from a source, in pieces: a line is complete at its '\n' (OutputDebugStringA is often called with the message
 * then "\n"). Thread-safe. */
void debuglog_add(const char *source, const char *text);
/* The last max complete lines, oldest first; returns how many. *total: lines logged since start. */
int debuglog_last(char out[][DEBUGLOG_LINE], int max, uint32_t *total);
#endif
