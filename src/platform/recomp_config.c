/*
 * Settings file for a recompiled title: INI keys -> environment variables.
 * See recomp_config.h.
 */
#include "recomp_config.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define cfg_stricmp  _stricmp
#define cfg_strnicmp _strnicmp
static int cfg_setenv(const char *name, const char *value)
{
    return _putenv_s(name, value) == 0;
}
#else
#include <strings.h>
#define cfg_stricmp  strcasecmp
#define cfg_strnicmp strncasecmp
static int cfg_setenv(const char *name, const char *value)
{
    return setenv(name, value, 1) == 0;
}
#endif

/* ── Standard keys ─────────────────────────────────────────────────────── */

static const char *const k_renderer[] = { "gpu=d3d11", "d3d11=d3d11", "cpu=cpu", NULL };
static const char *const k_display_mode[] = {
    "windowed=windowed", "window=windowed", "borderless=borderless",
    "fullscreen=borderless", "exclusive=exclusive", NULL
};
static const char *const k_aa[] = {
    "off=off", "none=off", "smaa=smaa", "post=post",
    "msaa2=msaa2", "msaa4=msaa4", "msaa8=msaa8",
    "msaa2+smaa=msaa2+smaa", "msaa4+smaa=msaa4+smaa", "msaa8+smaa=msaa8+smaa",
    "msaa2+post=msaa2+post", "msaa4+post=msaa4+post", "msaa8+post=msaa8+post", NULL
};

static const char *const k_gpu[] = {
    "default=default", "high=high", "high_performance=high", "low=low",
    "power_saving=low", NULL
};

static const char *const k_crt[] = {
    "off=off", "none=off", "on=flat", "flat=flat", "curved=curved", NULL
};

static const char *const k_diagonal[] = { "round=round", "full=full", NULL };

const RecompConfigKey recomp_config_std_keys[] = {
    { "graphics", "renderer",              "RECOMP_GPU",           RECOMP_CFG_ENUM, 0, 0,  k_renderer },
    { "graphics", "gpu",                   "RECOMP_GPU_ADAPTER",   RECOMP_CFG_ENUM, 0, 0,  k_gpu },
    { "graphics", "resolution_scale",      "RECOMP_GPU_SCALE",     RECOMP_CFG_INT_AUTO, 1, 8, NULL },
    { "graphics", "anisotropic_filtering", "RECOMP_GPU_ANISO",     RECOMP_CFG_INT,  0, 16, NULL },
    { "graphics", "anti_aliasing",         "RECOMP_GPU_AA",        RECOMP_CFG_ENUM, 0, 0,  k_aa },
    { "graphics", "vsync",                 "RECOMP_PRESENT_VSYNC", RECOMP_CFG_BOOL, 0, 0,  NULL },
    { "graphics", "sharpening",            "RECOMP_GPU_SHARPEN",   RECOMP_CFG_INT,  0, 100, NULL },
    { "graphics", "crt_filter",            "RECOMP_GPU_CRT",       RECOMP_CFG_ENUM, 0, 0,  k_crt },
    { "graphics", "texture_pack",          "RECOMP_GPU_TEX_PACK",  RECOMP_CFG_STRING, 0, 0, NULL },
    { "graphics", "texture_dump",          "RECOMP_GPU_TEX_DUMP",  RECOMP_CFG_STRING, 0, 0, NULL },
    { "display",  "mode",                  "RECOMP_DISPLAY_MODE",  RECOMP_CFG_ENUM, 0, 0,  k_display_mode },
    { "display",  "resolution",            "RECOMP_DISPLAY_RESOLUTION", RECOMP_CFG_SIZE, 0, 0, NULL },
    { "display",  "refresh_rate",          "RECOMP_DISPLAY_REFRESH", RECOMP_CFG_INT, 0, 1000, NULL },
    { "display",  "monitor",               "RECOMP_DISPLAY_MONITOR", RECOMP_CFG_INT, 0, 16, NULL },
    { "display",  "fullscreen",            "RECOMP_FULLSCREEN",    RECOMP_CFG_BOOL, 0, 0,  NULL },
    { "display",  "window_scale",          "RECOMP_WINDOW_SCALE",  RECOMP_CFG_INT,  1, 8,  NULL },
    { "display",  "widescreen",            "RECOMP_VIDEO_WIDESCREEN", RECOMP_CFG_BOOL, 0, 0, NULL },
    { "display",  "hdr",                   "RECOMP_GPU_HDR",       RECOMP_CFG_BOOL, 0, 0,  NULL },
    { "display",  "hdr_paper_white",       "RECOMP_GPU_HDR_PAPER_WHITE", RECOMP_CFG_INT, 80, 1000, NULL },
    { "display",  "hdr_peak",              "RECOMP_GPU_HDR_PEAK",  RECOMP_CFG_INT,  0, 10000, NULL },
    { "display",  "hor_plus",              "RECOMP_VIDEO_HOR_PLUS", RECOMP_CFG_BOOL, 0, 0, NULL },
    { "input",    "keyboard",              "RECOMP_KEYBOARD",      RECOMP_CFG_BOOL, 0, 0,  NULL },
    { "input",    "keyboard_mouse",        "RECOMP_MKB",           RECOMP_CFG_BOOL, 0, 0,  NULL },
    /* Mouse aiming (mkb_input.c). */
    { "mouse",    "look_hold",             "RECOMP_MKB_LOOK_HOLD", RECOMP_CFG_STRING, 0, 0, NULL },
    { "mouse",    "sensitivity",           "RECOMP_MKB_SENS",      RECOMP_CFG_STRING, 0, 0, NULL },
    { "mouse",    "invert_y",              "RECOMP_MKB_INVERT_Y",  RECOMP_CFG_BOOL, 0, 0,  NULL },
    { "mouse",    "smoothing",             "RECOMP_MKB_SMOOTH",    RECOMP_CFG_INT,  0, 500, NULL },
    /* Keyboard bindings (keyboard.c): keys and mouse buttons by name. */
    { "controls", "dpad_up",             "RECOMP_KEY_DPAD_UP",    RECOMP_CFG_STRING, 0, 0, NULL },
    { "controls", "dpad_down",           "RECOMP_KEY_DPAD_DOWN",  RECOMP_CFG_STRING, 0, 0, NULL },
    { "controls", "dpad_left",           "RECOMP_KEY_DPAD_LEFT",  RECOMP_CFG_STRING, 0, 0, NULL },
    { "controls", "dpad_right",          "RECOMP_KEY_DPAD_RIGHT", RECOMP_CFG_STRING, 0, 0, NULL },
    { "controls", "start",               "RECOMP_KEY_START",      RECOMP_CFG_STRING, 0, 0, NULL },
    { "controls", "back",                "RECOMP_KEY_BACK",       RECOMP_CFG_STRING, 0, 0, NULL },
    { "controls", "left_thumb",          "RECOMP_KEY_LEFT_THUMB", RECOMP_CFG_STRING, 0, 0, NULL },
    { "controls", "right_thumb",         "RECOMP_KEY_RIGHT_THUMB", RECOMP_CFG_STRING, 0, 0, NULL },
    { "controls", "a",                   "RECOMP_KEY_A",          RECOMP_CFG_STRING, 0, 0, NULL },
    { "controls", "b",                   "RECOMP_KEY_B",          RECOMP_CFG_STRING, 0, 0, NULL },
    { "controls", "x",                   "RECOMP_KEY_X",          RECOMP_CFG_STRING, 0, 0, NULL },
    { "controls", "y",                   "RECOMP_KEY_Y",          RECOMP_CFG_STRING, 0, 0, NULL },
    { "controls", "black",               "RECOMP_KEY_BLACK",      RECOMP_CFG_STRING, 0, 0, NULL },
    { "controls", "white",               "RECOMP_KEY_WHITE",      RECOMP_CFG_STRING, 0, 0, NULL },
    { "controls", "left_trigger",        "RECOMP_KEY_LEFT_TRIGGER", RECOMP_CFG_STRING, 0, 0, NULL },
    { "controls", "right_trigger",       "RECOMP_KEY_RIGHT_TRIGGER", RECOMP_CFG_STRING, 0, 0, NULL },
    { "controls", "left_stick_up",       "RECOMP_KEY_LEFT_STICK_UP", RECOMP_CFG_STRING, 0, 0, NULL },
    { "controls", "left_stick_down",     "RECOMP_KEY_LEFT_STICK_DOWN", RECOMP_CFG_STRING, 0, 0, NULL },
    { "controls", "left_stick_left",     "RECOMP_KEY_LEFT_STICK_LEFT", RECOMP_CFG_STRING, 0, 0, NULL },
    { "controls", "left_stick_right",    "RECOMP_KEY_LEFT_STICK_RIGHT", RECOMP_CFG_STRING, 0, 0, NULL },
    { "controls", "right_stick_up",      "RECOMP_KEY_RIGHT_STICK_UP", RECOMP_CFG_STRING, 0, 0, NULL },
    { "controls", "right_stick_down",    "RECOMP_KEY_RIGHT_STICK_DOWN", RECOMP_CFG_STRING, 0, 0, NULL },
    { "controls", "right_stick_left",    "RECOMP_KEY_RIGHT_STICK_LEFT", RECOMP_CFG_STRING, 0, 0, NULL },
    { "controls", "right_stick_right",   "RECOMP_KEY_RIGHT_STICK_RIGHT", RECOMP_CFG_STRING, 0, 0, NULL },
    { "controls", "walk",                "RECOMP_KEY_WALK",       RECOMP_CFG_STRING, 0, 0, NULL },
    { "controls", "walk_scale",          "RECOMP_KEY_WALK_SCALE", RECOMP_CFG_STRING, 0, 0, NULL },
    { "controls", "diagonal",              "RECOMP_KEY_DIAGONAL",   RECOMP_CFG_ENUM, 0, 0, k_diagonal },
    /* Play-testing: a log file, F12 screenshots, stutter lines. */
    { "debug",    "log_file",              "RECOMP_LOG_FILE",       RECOMP_CFG_STRING, 0, 0, NULL },
    { "debug",    "screenshot_dir",        "RECOMP_SCREENSHOT_DIR", RECOMP_CFG_STRING, 0, 0, NULL },
    { "debug",    "hitch_ms",              "RECOMP_HITCH_MS",       RECOMP_CFG_INT,  0, 10000, NULL },
    { "debug",    "hang_dump",             "RECOMP_HANG_DUMP",      RECOMP_CFG_INT,  0, 3600, NULL },
};
const size_t recomp_config_std_key_count =
    sizeof recomp_config_std_keys / sizeof recomp_config_std_keys[0];

/* ── Names the file set ────────────────────────────────────────────────── */

/* Variables this process set from the file, so a later line for the same
 * variable replaces the value (last one wins) while the starting
 * environment still beats both. */
#define MAX_SET 128
static char *s_set[MAX_SET];
static int   s_nset;

static int set_by_file(const char *name)
{
    int i;
    for (i = 0; i < s_nset; i++)
        if (strcmp(s_set[i], name) == 0)
            return 1;
    return 0;
}

static void apply(const char *file, int line, const char *name, const char *value,
                  const char *what)
{
    if (getenv(name) && !set_by_file(name)) {
        fprintf(stderr, "[CONFIG] %s:%d: %s ignored: %s is set in the environment\n",
                file, line, what, name);
        return;
    }
    if (!cfg_setenv(name, value)) {
        fprintf(stderr, "[CONFIG] %s:%d: could not set %s\n", file, line, name);
        return;
    }
    if (!set_by_file(name) && s_nset < MAX_SET) {
        size_t n = strlen(name) + 1;
        if ((s_set[s_nset] = (char *)malloc(n)) != NULL)
            memcpy(s_set[s_nset++], name, n);
    }
    fprintf(stderr, "[CONFIG] %s -> %s=%s\n", what, name, value);
}

/* ── Values ────────────────────────────────────────────────────────────── */

/* Turns the file's value into the variable's; NULL if it is not valid. */
static const char *convert(const RecompConfigKey *k, const char *v, char *buf, size_t cap)
{
    switch (k->type) {
    case RECOMP_CFG_SIZE: {
        char *end;
        long w, h;
        if (!cfg_stricmp(v, "desktop") || !cfg_stricmp(v, "auto"))
            return "desktop";
        w = strtol(v, &end, 10);
        if (end == v || (*end != 'x' && *end != 'X' && *end != '*'))
            return NULL;
        h = strtol(end + 1, &end, 10);
        if (*end || w < 320 || h < 240 || w > 16384 || h > 16384)
            return NULL;
        snprintf(buf, cap, "%ldx%ld", w, h);
        return buf;
    }
    case RECOMP_CFG_INT_AUTO:
        if (!cfg_stricmp(v, "auto"))
            return "auto";
        /* fall through */
    case RECOMP_CFG_INT: {
        char *end;
        long n = strtol(v, &end, 10);
        if (end == v || *end)
            return NULL;
        if (n < k->min) n = k->min;
        if (n > k->max) n = k->max;
        snprintf(buf, cap, "%ld", n);
        return buf;
    }
    case RECOMP_CFG_BOOL:
        if (!cfg_stricmp(v, "on") || !cfg_stricmp(v, "true") || !cfg_stricmp(v, "yes")
            || !strcmp(v, "1"))
            return "1";
        if (!cfg_stricmp(v, "off") || !cfg_stricmp(v, "false") || !cfg_stricmp(v, "no")
            || !strcmp(v, "0"))
            return "0";
        return NULL;
    case RECOMP_CFG_ENUM: {
        const char *const *c;
        size_t n = strlen(v);
        for (c = k->choices; c && *c; c++) {
            const char *eq = strchr(*c, '=');
            if (eq && (size_t)(eq - *c) == n && cfg_strnicmp(*c, v, n) == 0)
                return eq + 1;
        }
        return NULL;
    }
    default:
        return v;
    }
}

static const RecompConfigKey *find_key(const RecompConfigKey *keys, size_t n,
                                       const char *section, const char *key)
{
    size_t i;
    for (i = 0; keys && i < n; i++)
        if (!cfg_stricmp(keys[i].section, section) && !cfg_stricmp(keys[i].key, key))
            return &keys[i];
    return NULL;
}

/* ── Parsing ───────────────────────────────────────────────────────────── */

static char *trim(char *s)
{
    char *e;
    while (isspace((unsigned char)*s))
        s++;
    e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1]))
        *--e = '\0';
    return s;
}

/* Cuts a comment: ';' or '#' at the start or after whitespace. */
static void cut_comment(char *s)
{
    char *p;
    for (p = s; *p; p++)
        if ((*p == ';' || *p == '#') && (p == s || isspace((unsigned char)p[-1]))) {
            *p = '\0';
            return;
        }
}

int recomp_config_load(const char *path,
                       const RecompConfigKey *keys1, size_t n1,
                       const RecompConfigKey *keys2, size_t n2)
{
    FILE *f = fopen(path, "r");
    char raw[1024], section[64] = "";
    int line = 0;

    if (!f)
        return 0;
    fprintf(stderr, "[CONFIG] reading %s\n", path);
    while (fgets(raw, sizeof raw, f)) {
        char *s, *eq, *key, *val, what[160], buf[32];
        const RecompConfigKey *k;
        const char *out;

        line++;
        s = raw;
        if (line == 1 && (unsigned char)s[0] == 0xEF && (unsigned char)s[1] == 0xBB
            && (unsigned char)s[2] == 0xBF)
            s += 3;                                     /* UTF-8 BOM */
        cut_comment(s);
        s = trim(s);
        if (!*s)
            continue;
        if (*s == '[') {
            char *end = strchr(s, ']');
            if (!end) {
                fprintf(stderr, "[CONFIG] %s:%d: bad section line\n", path, line);
                continue;
            }
            *end = '\0';
            snprintf(section, sizeof section, "%s", trim(s + 1));
            continue;
        }
        if ((eq = strchr(s, '=')) == NULL) {
            fprintf(stderr, "[CONFIG] %s:%d: expected key = value\n", path, line);
            continue;
        }
        *eq = '\0';
        key = trim(s);
        val = trim(eq + 1);
        snprintf(what, sizeof what, "[%s] %s = %s", section, key, val);
        if (!*val)
            continue;                                   /* empty: keep the default */
        if (!cfg_stricmp(section, "env")) {
            apply(path, line, key, val, what);
            continue;
        }
        k = find_key(keys1, n1, section, key);
        if (!k)
            k = find_key(keys2, n2, section, key);
        if (!k) {
            fprintf(stderr, "[CONFIG] %s:%d: unknown setting [%s] %s\n", path, line, section, key);
            continue;
        }
        if ((out = convert(k, val, buf, sizeof buf)) == NULL) {
            fprintf(stderr, "[CONFIG] %s:%d: %s: not a valid value\n", path, line, what);
            continue;
        }
        apply(path, line, k->env, out, what);
    }
    fclose(f);
    return 1;
}

void recomp_config_defaults(const char *const *pairs)
{
    char name[128];
    for (; pairs && *pairs; pairs++) {
        const char *eq = strchr(*pairs, '=');
        size_t n;
        if (!eq || (n = (size_t)(eq - *pairs)) >= sizeof name)
            continue;
        memcpy(name, *pairs, n);
        name[n] = '\0';
        if (!getenv(name))
            cfg_setenv(name, eq + 1);
    }
}

int recomp_config_write_default(const char *path, const char *text)
{
    FILE *f = fopen(path, "r");
    if (f) {
        fclose(f);
        return 0;
    }
    if ((f = fopen(path, "w")) == NULL)
        return 0;
    fputs(text, f);
    fclose(f);
    fprintf(stderr, "[CONFIG] wrote default settings to %s\n", path);
    return 1;
}

const char *recomp_config_path(const char *name)
{
    const char *e = getenv("RECOMP_CONFIG");
    return (e && *e) ? e : name;
}

/* ── Log file ──────────────────────────────────────────────────────────── */

#ifdef _WIN32
#include <windows.h>
#include <time.h>

int recomp_config_open_log(void)
{
    const char *path = getenv("RECOMP_LOG_FILE");
    HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
    char prev[1024];
    size_t n;
    FILE *f;
    time_t now;
    char when[64];

    if (!path || !*path)
        return 0;
    /* Output already goes somewhere (a console, a file, a pipe): keep it. */
    if (err && err != INVALID_HANDLE_VALUE && GetFileType(err) != FILE_TYPE_UNKNOWN)
        return 0;
    n = strlen(path);
    if (n > 4 && !cfg_stricmp(path + n - 4, ".log"))
        snprintf(prev, sizeof prev, "%.*s.prev.log", (int)(n - 4), path);
    else
        snprintf(prev, sizeof prev, "%s.prev", path);
    MoveFileExA(path, prev, MOVEFILE_REPLACE_EXISTING);
    /* Created empty, then both streams append: each write lands at the end,
     * so stdout and stderr interleave in the order they were written. */
    if ((f = fopen(path, "w")) == NULL)
        return 0;
    fclose(f);
    if (!freopen(path, "a", stderr))
        return 0;
    freopen(path, "a", stdout);
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    now = time(NULL);
    strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S", localtime(&now));
    fprintf(stderr, "[LOG] %s, started %s\n", path, when);
    return 1;
}
#else
int recomp_config_open_log(void)
{
    return 0;
}
#endif
