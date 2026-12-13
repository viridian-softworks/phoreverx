/**
 * pso.ini: the player's settings, as the RECOMP_* switches the runtime reads.
 *
 * Read once at startup. A switch already in the environment wins over the
 * file, and the file wins over pso_set_defaults. A missing file is written
 * with the defaults.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#include "host.h"

#if !defined(_WIN32)
#define _putenv_s(name, value) setenv(name, value, 1)
#endif

#define SETTINGS_FILE "pso.ini"     /* in the working directory, as private/disc */

static const struct {
    const char *section, *key, *env, *def, *help;
} s_settings[] = {
    { "Display", "Fullscreen", "RECOMP_FULLSCREEN", "0",
      "1 starts the game in fullscreen. F11 or Alt+Enter switches while it runs." },
    { "Display", "WindowScale", "RECOMP_WINDOW_SCALE", "2",
      "Window size, as a multiple of the game's 640x480: 1 to 8, or less if it doesn't fit the screen." },
    { "Display", "VSync", "RECOMP_PRESENT_VSYNC", "1",
      "1 waits for the monitor, so the picture doesn't tear." },
    { "Display", "Filter", "RECOMP_PRESENT_FILTER", "linear",
      "How the picture is enlarged: linear (smooth) or point (hard pixels)." },
    { "Graphics", "Anisotropy", "RECOMP_GPUBE_ANISO", "1",
      "Keeps floors sharp into the distance: 2, 4, 8 or 16. 1 is off, as on the Xbox." },
    { "Input", "Keyboard", "RECOMP_KEYBOARD", "1",
      "1 lets the keyboard act as controller 1." },
    { "Input", "Rumble", "RECOMP_RUMBLE", "1",
      "1 lets the game shake the controller." },
};
#define SETTING_COUNT (sizeof(s_settings) / sizeof(s_settings[0]))

static void write_defaults(void)
{
    const char *section = "";
    FILE *f = fopen(SETTINGS_FILE, "w");
    size_t i;

    if (!f) {
        fprintf(stderr, "[SETTINGS] cannot write %s\n", SETTINGS_FILE);
        return;
    }
    fprintf(f, "; PSO settings, read when the game starts. Delete this file to get the defaults back.\n");
    for (i = 0; i < SETTING_COUNT; i++) {
        if (strcmp(section, s_settings[i].section)) {
            section = s_settings[i].section;
            fprintf(f, "\n[%s]\n", section);
        }
        fprintf(f, "; %s\n%s = %s\n", s_settings[i].help, s_settings[i].key, s_settings[i].def);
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

void pso_load_settings(void)
{
    char line[256];
    FILE *f = fopen(SETTINGS_FILE, "r");

    if (!f) {
        write_defaults();
        return;
    }
    while (fgets(line, sizeof line, f)) {
        char *s = line, *eq, *key, *value;
        size_t i;

        if (!strncmp(s, "\xEF\xBB\xBF", 3))     /* Notepad's UTF-8 mark */
            s += 3;
        s = trim(s);
        /* The section names are only for reading: no two keys are the same. */
        if (!*s || *s == ';' || *s == '#' || *s == '[')
            continue;
        eq = strchr(s, '=');
        if (!eq) {
            fprintf(stderr, "[SETTINGS] %s: not understood: %s\n", SETTINGS_FILE, s);
            continue;
        }
        *eq = 0;
        key = trim(s);
        value = trim(eq + 1);
        for (i = 0; i < SETTING_COUNT && !same(key, s_settings[i].key); i++)
            ;
        if (i == SETTING_COUNT)
            fprintf(stderr, "[SETTINGS] %s: unknown setting %s\n", SETTINGS_FILE, key);
        else if (*value && !getenv(s_settings[i].env))
            _putenv_s(s_settings[i].env, value);
    }
    fclose(f);
}
