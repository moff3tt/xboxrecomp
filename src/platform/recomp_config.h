/*
 * Settings file for a recompiled title.
 *
 * Every runtime switch is an environment variable (docs/runtime/
 * environment-variables.md), read with getenv where it is used. A player
 * should not need a shell script to set them, so a game's main() turns an
 * INI file into those variables before anything reads them:
 *
 *     [graphics]
 *     resolution_scale = 3        ; RECOMP_GPU_SCALE=3
 *
 * Three layers, strongest first:
 *   1. the environment the process started with (testing, run scripts);
 *   2. the INI file (what a player or a launcher edits);
 *   3. the game's own defaults (recomp_config_defaults: what the title needs
 *      to run at all, which is not a player's choice).
 *
 * Keys are a table (RecompConfigKey). recomp_config_std_keys covers the
 * switches every title shares (renderer, resolution, filtering, window,
 * input); a game adds its own. An [env] section sets any variable by its
 * own name, for switches without a friendly key. Unknown keys and bad
 * values are reported and ignored, never fatal.
 */
#ifndef RECOMP_CONFIG_H
#define RECOMP_CONFIG_H

#include <stddef.h>

typedef enum {
    RECOMP_CFG_INT,     /* whole number within [min, max] */
    RECOMP_CFG_BOOL,    /* on/off, true/false, yes/no, 1/0 -> "1" / "0" */
    RECOMP_CFG_ENUM,    /* one of `choices`: "word=value" pairs */
    RECOMP_CFG_STRING,  /* passed as written */
    RECOMP_CFG_INT_AUTO,/* as RECOMP_CFG_INT, or "auto" */
    RECOMP_CFG_SIZE     /* "WxH" -> "WxH"; "desktop" (or "auto") -> "desktop" */
} RecompConfigType;

typedef struct {
    const char *section;            /* INI section, case-insensitive */
    const char *key;                /* INI key, case-insensitive */
    const char *env;                /* variable it sets */
    RecompConfigType type;
    int min, max;                   /* RECOMP_CFG_INT */
    const char *const *choices;     /* RECOMP_CFG_ENUM: NULL-terminated */
} RecompConfigKey;

extern const RecompConfigKey recomp_config_std_keys[];
extern const size_t recomp_config_std_key_count;

/* Applies the INI file at `path` with two key tables (either may be NULL):
 * each value sets its variable unless the starting environment already had
 * it. Returns 1 if the file was read, 0 if it does not exist. */
int recomp_config_load(const char *path,
                       const RecompConfigKey *keys1, size_t n1,
                       const RecompConfigKey *keys2, size_t n2);

/* Sets each "NAME=value" of the NULL-terminated list that neither the
 * environment nor the INI file has set. Call after recomp_config_load. */
void recomp_config_defaults(const char *const *pairs);

/* Writes `text` to `path` if no file is there, so a first run leaves a
 * commented settings file to edit. Returns 1 if it wrote one. */
int recomp_config_write_default(const char *path, const char *text);

/* Where the settings file lives: $RECOMP_CONFIG if set, else `name` in the
 * working directory (the same place the game's files are resolved from). */
const char *recomp_config_path(const char *name);

/* RECOMP_LOG_FILE=<path>: when the process has no stderr of its own (a
 * GUI program started from Explorer or a shortcut), stdout and stderr go to
 * <path>, and the previous run's log is kept as <path minus .log>.prev.log.
 * A run whose output is already redirected (run.sh) keeps it. Returns 1 if
 * the log file was opened. Call after the settings are loaded. */
int recomp_config_open_log(void);

#endif /* RECOMP_CONFIG_H */
