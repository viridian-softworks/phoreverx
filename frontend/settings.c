#if defined(_MSC_VER)
#define _CRT_SECURE_NO_WARNINGS
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#include "settings.h"

#if !defined(_WIN32)
#define _putenv_s(name, value) setenv(name, value, 1)
#endif

#define SETTINGS_FILE "pso.ini"     /* in the working directory, as private/disc */

static const SettingChoice s_off_on[] = { { "0", "Off" }, { "1", "On" }, { 0 } };
static const SettingChoice s_scales[] = {
    { "1", "640 x 480" }, { "2", "1280 x 960" }, { "3", "1920 x 1440" }, { "4", "2560 x 1920" },
    { "5", "3200 x 2400" }, { "6", "3840 x 2880" }, { "7", "4480 x 3360" }, { "8", "5120 x 3840" }, { 0 }
};
static const SettingChoice s_filters[] = { { "linear", "Smooth" }, { "point", "Sharp" }, { 0 } };
static const SettingChoice s_aniso[] = {
    { "1", "Off" }, { "2", "2x" }, { "4", "4x" }, { "8", "8x" }, { "16", "16x" }, { 0 }
};

const Setting g_settings[SETTING_COUNT] = {
    [SET_FULLSCREEN] = { "Display", "Fullscreen", "RECOMP_FULLSCREEN", "0", "Fullscreen",
        "F11 and Alt+Enter switch too.", 0, s_off_on },
    [SET_WINDOW_SCALE] = { "Display", "WindowScale", "RECOMP_WINDOW_SCALE", "2", "Window size",
        "The largest that fits is used if this one doesn't.", 0, s_scales },
    [SET_VSYNC] = { "Display", "VSync", "RECOMP_PRESENT_VSYNC", "1", "VSync",
        "Waits for the monitor, so the picture doesn't tear.", 0, s_off_on },
    [SET_FILTER] = { "Display", "Filter", "RECOMP_PRESENT_FILTER", "linear", "Picture scaling",
        "How the game's 640 x 480 picture is enlarged: smoothly, or with hard pixels.", 0, s_filters },
    [SET_ANISOTROPY] = { "Graphics", "Anisotropy", "RECOMP_GPUBE_ANISO", "1", "Anisotropic filtering",
        "Keeps floors sharp into the distance. Off is as on the Xbox.", 1, s_aniso },
    [SET_KEYBOARD] = { "Input", "Keyboard", "RECOMP_KEYBOARD", "1", "Keyboard as controller 1",
        "Lets the keyboard play as controller 1.", 1, s_off_on },
    [SET_RUMBLE] = { "Input", "Rumble", "RECOMP_RUMBLE", "1", "Rumble",
        "Lets the game shake the controller.", 1, s_off_on },
};

static char s_value[SETTING_COUNT][32];     /* empty: the default */

const char *setting_value(int i)
{
    return *s_value[i] ? s_value[i] : g_settings[i].def;
}

/* With a comment: what it does, and the values it takes. */
static void write_setting(FILE *f, int i, const char *value)
{
    const SettingChoice *c;

    fprintf(f, "; %s\n;", g_settings[i].help);
    for (c = g_settings[i].choices; c->value; c++)
        fprintf(f, " %s = %s%s", c->value, c->name, c[1].value ? "," : "\n");
    fprintf(f, "%s = %s\n", g_settings[i].key, value);
}

static void write_defaults(void)
{
    const char *section = "";
    FILE *f = fopen(SETTINGS_FILE, "w");
    int i;

    if (!f) {
        fprintf(stderr, "[SETTINGS] cannot write %s\n", SETTINGS_FILE);
        return;
    }
    fprintf(f, "; PSO settings, read when the game starts. Delete this file to get the defaults back.\n");
    for (i = 0; i < SETTING_COUNT; i++) {
        if (strcmp(section, g_settings[i].section)) {
            section = g_settings[i].section;
            fprintf(f, "\n[%s]\n", section);
        }
        write_setting(f, i, g_settings[i].def);
    }
    fclose(f);
}

static char *trim(char *s)
{
    char *end = s + strlen(s);
    while (end > s && isspace((unsigned char)end[-1]))
        *--end = 0;
    while (isspace((unsigned char)*s))
        s++;
    return s;
}

static int same(const char *a, const char *b)
{
    while (*a && tolower((unsigned char)*a) == tolower((unsigned char)*b))
        a++, b++;
    return !*a && !*b;
}

/* The setting a line of the file gives, and its value; cuts the line up. */
enum { LINE_EMPTY = -1, LINE_BAD = -2 };
static int parse(char *line, char **value)
{
    char *eq, *key;
    int i;

    if (!strncmp(line, "\xEF\xBB\xBF", 3))      /* Notepad's UTF-8 mark */
        line += 3;
    line = trim(line);
    /* The section names are only for reading: no two keys are the same. */
    if (!*line || *line == ';' || *line == '#' || *line == '[')
        return LINE_EMPTY;
    eq = strchr(line, '=');
    if (!eq)
        return LINE_BAD;
    *eq = 0;
    key = trim(line);
    *value = trim(eq + 1);
    for (i = 0; i < SETTING_COUNT; i++)
        if (same(key, g_settings[i].key))
            return i;
    return LINE_BAD;
}

void settings_load(void)
{
    char line[256], copy[256], *value;
    FILE *f;
    int i;

    for (i = 0; i < SETTING_COUNT; i++) {
        const char *e = getenv(g_settings[i].env);
        snprintf(s_value[i], sizeof s_value[i], "%s", e ? e : "");
    }
    f = fopen(SETTINGS_FILE, "r");
    if (!f) {
        write_defaults();
        return;
    }
    while (fgets(line, sizeof line, f)) {
        strcpy(copy, line);
        i = parse(line, &value);
        if (i == LINE_BAD)
            fprintf(stderr, "[SETTINGS] %s: not understood: %s\n", SETTINGS_FILE, trim(copy));
        else if (i >= 0 && !getenv(g_settings[i].env))
            snprintf(s_value[i], sizeof s_value[i], "%s", value);
    }
    fclose(f);
}

void settings_export(void)
{
    int i;
    for (i = 0; i < SETTING_COUNT; i++)
        _putenv_s(g_settings[i].env, setting_value(i));
}

/* The whole file, or NULL. */
static char *read_file(void)
{
    FILE *f = fopen(SETTINGS_FILE, "rb");
    char *text = NULL;
    long size;

    if (!f)
        return NULL;
    if (!fseek(f, 0, SEEK_END) && (size = ftell(f)) >= 0 && (text = malloc((size_t)size + 1)) != NULL) {
        rewind(f);
        text[fread(text, 1, (size_t)size, f)] = 0;
    }
    fclose(f);
    return text;
}

int setting_change(int setting, const char *value)
{
    const Setting *s = &g_settings[setting];
    char *text, *p, *end, *ignored;
    int found = 0, ok;
    FILE *f;

    snprintf(s_value[setting], sizeof s_value[setting], "%s", value);
    text = read_file();
    if (!text) {
        write_defaults();
        text = read_file();
    }
    f = text ? fopen(SETTINGS_FILE, "wb") : NULL;
    if (!f) {
        fprintf(stderr, "[SETTINGS] cannot write %s\n", SETTINGS_FILE);
        free(text);
        return 0;
    }
    for (p = text; *p; p = end) {
        char line[256];
        size_t n = strcspn(p, "\r\n");

        end = p + n + strspn(p + n, "\r\n");    /* with any empty lines after it */
        snprintf(line, sizeof line, "%.*s", (int)n, p);
        if (parse(line, &ignored) == setting) {
            fprintf(f, "%s = %s", s->key, value);
            fwrite(p + n, 1, (size_t)(end - p) - n, f);
            found = 1;
        } else {
            fwrite(p, 1, (size_t)(end - p), f);
        }
    }
    if (!found) {
        fprintf(f, "\n[%s]\n", s->section);
        write_setting(f, setting, value);
    }
    ok = !ferror(f);
    ok = !fclose(f) && ok;
    free(text);
    return ok;
}
