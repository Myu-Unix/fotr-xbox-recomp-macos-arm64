/* The settings file, ./fotr.ini (runtime/config.c): the port's user settings, read once at start and written back
 * by the F2 menu. Each key `k` is the environment variable FOTR_<K> (`60fps` is FOTR_60FPS): an environment variable
 * set for one run overrides the file's line. */
#ifndef FOTR_CONFIG_H
#define FOTR_CONFIG_H
#ifdef __cplusplus
extern "C" {
#endif

#define CONFIG_FILE "fotr.ini"

/* Reads ./fotr.ini (writes a commented default one if there is none) and exports each setting as FOTR_<KEY> unless
 * that variable is already set, so the rest of the runtime reads its settings with getenv as before. Call it first. */
void config_load(void);
/* The setting's value: one set by config_set this run, else the environment variable, else the file's line, else
 * NULL */
const char *config_get(const char *key);
/* Stores a setting in the file, its comments and other lines kept. Call it from one thread (the window's). */
void config_set(const char *key, const char *value);
void config_set_int(const char *key, int value);

#ifdef __cplusplus
}
#endif
#endif
